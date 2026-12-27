#include "trait_metafunction.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <iterator>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <utility>

#include "cpp1_text.hpp"
#include "cpp1_type_renderer.hpp"
#include "diagnostic_codes.hpp"
#include "generated_members.hpp"
#include "ir_walk.hpp"
#include "metafunction_names.hpp"
#include "name_spelling.hpp"
#include "scope_model.hpp"
#include "trait_lookup.hpp"
#include "trait_names.hpp"

namespace cppfrontier {

namespace {

using trait_names::implementer;

// How many aliases of a type are followed.
constexpr auto max_alias_depth = 16;

// The codes that this file reports in several places.
constexpr auto impl_arguments_code = "impl-arguments";
constexpr auto impl_member_kind_code = "impl-member-kind";
constexpr auto impl_scope_code = "impl-scope";
constexpr auto trait_function_conflict_code = "trait-function-conflict";
constexpr auto trait_function_form_code = "trait-function-form";
constexpr auto trait_generated_code_code = "trait-generated-code";
constexpr auto trait_generated_name_code = "trait-generated-name";
constexpr auto trait_member_kind_code = "trait-member-kind";

auto add_error(std::vector<diagnostic>& diagnostics, const source_span& span, std::string code,
               std::string message) -> void {
    diagnostics.push_back({std::move(code), diagnostic_severity::error, span, std::move(message)});
}

// `::a::b::name` for the symbol `id`. When `spelled`, as Cpp1 code names it,
// an anonymous namespace is skipped, since qualified lookup in the enclosing
// namespace finds its names.
auto qualified_name(const ir_program& program, symbol_id id, bool spelled = true) -> std::string {
    auto result = std::string{};
    for (const auto* found = find_symbol(program, id); found != nullptr;
         found = find_symbol(program, found->parent)) {
        if (spelled && found->name == "_" && found->kind == declaration_kind::namespace_node) {
            continue;
        }
        result.insert(0, "::" + found->name);
    }
    return result;
}

// The qualified name of the scope declaring the symbol `id`; empty at file scope.
auto scope_name(const ir_program& program, symbol_id id) -> std::string {
    const auto* found = find_symbol(program, id);
    return found == nullptr ? std::string{} : qualified_name(program, found->parent, false);
}

// `this: Shape;` in a trait, a trait that a type implementing it must implement.
auto is_required_trait(const ir_declaration& member) -> bool {
    return member.kind == declaration_kind::object && member.name == "this";
}

// `Item: type;`, `Item: type == int;` or `Item: Show;` in a trait.
auto is_associated_type(const ir_declaration& member) -> bool {
    return member.is_associated_type || (member.kind == declaration_kind::type && !member.alias.empty()) ||
        (member.kind == declaration_kind::object && member.name != "this" &&
         member.type.kind == type_kind::name && member.body.empty() && member.alias.empty());
}

// `size: const int;` or `size: int == 3;` in a trait.
auto is_associated_constant(const ir_declaration& member) -> bool {
    return member.kind == declaration_kind::object && member.name != "this" && member.body.empty() &&
        !member.type.is_wildcard() && !member.is_lazy &&
        (member.type.kind == type_kind::constant || !member.alias.empty());
}

// Whether the trait `type` names `Self` outside the bodies of its functions.
auto declares_with_self(const ir_declaration& type) -> bool {
    const auto names_self = [](const type_id& value) {
        return detail::names_word(value.text, associated_type::self_name);
    };
    return std::ranges::any_of(type.template_parameters, [&](const template_parameter& value) {
        return names_self(value.type);
    }) || std::ranges::any_of(type.members, [&](const ir_declaration& member) {
        return !member.is_generated && (names_self(member.type) ||
            std::ranges::any_of(member.parameters, [&](const parameter& value) { return names_self(value.type); }));
    });
}

auto keyword(passing_style passing) -> std::string {
    switch (passing) {
    case passing_style::in: return {};
    case passing_style::in_ref: return "in_ref ";
    case passing_style::copy: return "copy ";
    case passing_style::inout: return "inout ";
    case passing_style::out: return "out ";
    case passing_style::move: return "move ";
    case passing_style::forward: return "forward ";
    }
    return {};
}

// `type` in a declaration, with the marker it is written with, `type T::x`.
auto cpp2_text(const type_id& type) -> std::string {
    return (type.has_type_marker ? "type " : "") + type.text;
}

// `type` as a template argument, where a type operator needs the marker.
auto argument_text(const type_id& type) -> std::string {
    return find_type_operator(type) != nullptr ? "type (" + type.text + ")" : cpp2_text(type);
}

auto argument_name(std::size_t index) -> std::string {
    return std::string{generated_name_prefix} + "arg" + std::to_string(index);
}

// `inout __cpp2_arg0: T, ...`, or with each parameter but an `out` one,
// which must be named, unnamed as `_`.
auto parameter_list(const trait_function& function, bool named) -> std::string {
    auto result = std::string{};
    for (auto index = std::size_t{0}; index < function.parameters.size(); ++index) {
        const auto& value = function.parameters[index];
        result += std::string{index == 0 ? "" : ", "} + keyword(value.passing) +
            (named || value.passing == passing_style::out ? argument_name(index) : "_") + ": " +
            cpp2_text(value.type);
    }
    return result;
}

// `__cpp2_arg0, out __cpp2_arg1, ...`, passing each parameter on.
auto argument_list(const trait_function& function) -> std::string {
    auto result = std::string{};
    for (auto index = std::size_t{0}; index < function.parameters.size(); ++index) {
        const auto passing = function.parameters[index].passing;
        result += (index == 0 ? "" : ", ") +
            std::string{passing == passing_style::out ? "out " :
                        passing == passing_style::move ? "move " : ""} +
            argument_name(index);
    }
    return result;
}

// ` -> T`, or nothing for void.
auto return_list(const trait_function& function) -> std::string {
    if (function.return_type.empty()) return {};
    return std::string{" -> "} + (function.returns_forward ? "forward " : "") +
        cpp2_text(function.return_type);
}

// `object, rest` for a function that takes an object, else `rest`.
auto after_object(const trait_function& function, const std::string& object, const std::string& rest)
    -> std::string {
    if (function.is_static) return rest;
    return object + (rest.empty() ? "" : ", ") + rest;
}

// `(inout this, k: int) -> T`, with `specifier` before `this`.
auto signature(const trait_function& function, std::string_view specifier, bool named)
    -> std::string {
    return "(" + after_object(function, std::string{specifier} + (function.is_inout ? "inout " : "") + "this",
                              parameter_list(function, named)) + ")" + return_list(function);
}

// ` = call;`, or a block discarding the result for a void function.
auto body(const trait_function& function, const std::string& call) -> std::string {
    return function.return_type.empty() ? " = { _ = " + call + "; }\n" : " = " + call + ";\n";
}

// `parameter`, the `index`th after `this`, as a parameter of a requires-expression.
auto cpp1_parameter(const type_id& type, passing_style passing, std::size_t index) -> std::string {
    const auto by_reference = passing == passing_style::inout || passing == passing_style::out ||
        type.kind == type_kind::constant;
    const auto declarator = std::string{passing == passing_style::move ? "&& "
        : by_reference ? "& " : "const& "} + argument_name(index);
    return render_cpp1_type_declaration(type, declarator, nullptr);
}

// The type `text`, Cpp2 of the program's `grammar`, in Cpp1.
auto cpp1_type(std::string_view text, expression_grammar grammar) -> std::string {
    return render_cpp1_type(parse_type(text, {}, grammar), nullptr);
}

// `name<first, arguments>` in Cpp1, `first` being Cpp1 already.
auto cpp1_instance(const trait_instance& value, expression_grammar grammar, const std::string& first = {})
    -> std::string {
    if (value.arguments.empty()) return template_instance(value.name, first, value.arguments);
    const auto rendered = cpp1_type(template_instance(value.name, {}, value.arguments), grammar);
    const auto open = rendered.find('<');
    return template_instance(rendered.substr(0, open), first,
                             rendered.substr(open + 1, rendered.size() - open - 2));
}

// Whether `name` is a concept of the standard library, `std::integral`.
auto names_std_concept(std::string_view name) -> bool {
    constexpr auto concepts = std::array<std::string_view, 75>{
        "assignable_from", "bidirectional_iterator", "common_reference_with", "common_with",
        "constructible_from", "contiguous_iterator", "convertible_to", "copy_constructible",
        "copyable", "default_initializable", "derived_from", "destructible",
        "equality_comparable", "equality_comparable_with", "equivalence_relation",
        "floating_point", "formattable", "forward_iterator", "incrementable",
        "indirect_binary_predicate", "indirect_equivalence_relation",
        "indirect_strict_weak_order", "indirect_unary_predicate", "indirectly_comparable",
        "indirectly_copyable", "indirectly_copyable_storable", "indirectly_movable",
        "indirectly_movable_storable", "indirectly_readable", "indirectly_regular_unary_invocable",
        "indirectly_swappable", "indirectly_unary_invocable", "indirectly_writable",
        "input_iterator", "input_or_output_iterator", "integral", "invocable", "mergeable",
        "movable", "move_constructible", "output_iterator", "permutable", "predicate",
        "random_access_iterator", "ranges::bidirectional_range", "ranges::borrowed_range",
        "ranges::common_range", "ranges::constant_range", "ranges::contiguous_range",
        "ranges::forward_range", "ranges::input_range", "ranges::output_range",
        "ranges::random_access_range", "ranges::range", "ranges::sized_range", "ranges::view",
        "ranges::viewable_range", "regular", "regular_invocable", "relation", "same_as",
        "semiregular", "sentinel_for", "signed_integral", "sized_sentinel_for", "sortable",
        "strict_weak_order", "swappable", "swappable_with", "three_way_comparable",
        "three_way_comparable_with", "totally_ordered", "totally_ordered_with",
        "uniform_random_bit_generator", "unsigned_integral"};
    drop_prefix(name, global_qualifier);
    return name.starts_with(std_qualifier) && std::ranges::binary_search(concepts, name.substr(std_qualifier.size()));
}

// The instance of the generic trait `trait` with `arguments`, one for each of
// its parameters. Its functions keep the types that the trait declares, which
// an instance names by their aliases.
auto instantiated(trait_info trait, const std::vector<std::string>& arguments) -> trait_info {
    auto names = std::vector<std::string>{};
    for (const auto& value : trait.parameters) names.push_back(value.name);
    if (names.empty()) return trait;
    const auto replace = [&](std::vector<std::string>& texts) {
        texts = with_names_replaced(std::move(texts), names, arguments);
    };
    const auto replace_types = [&](std::vector<associated_type>& values) {
        for (auto& value : values) {
            replace(value.trait.arguments);
            replace(value.bound.arguments);
        }
    };
    for (auto index = std::size_t{0}; index < names.size(); ++index) {
        trait.parameters[index].name = arguments[index];
        replace(trait.parameters[index].bound.arguments);
    }
    replace_types(trait.associated);
    for (auto& value : trait.required) replace(value.arguments);
    for (auto& function : trait.functions) {
        replace(function.trait.arguments);
        replace_types(function.associated);
    }
    return trait;
}

// The default of the template parameter `value`, or nothing.
auto default_argument(const template_parameter& value) -> std::string {
    return value.default_type.empty() ? value.default_value.source() : value.default_type.text;
}

// `arguments` of `trait`, then the defaults of the parameters without one,
// where the type `self` implements the trait.
auto with_defaults(std::vector<std::string> arguments, const trait_info& trait, const std::string& self)
    -> std::vector<std::string> {
    auto names = std::vector{std::string{associated_type::self_name}};
    auto values = std::vector{self};
    for (auto index = std::size_t{0}; index < trait.parameters.size(); ++index) {
        const auto& parameter = trait.parameters[index];
        if (index == arguments.size()) {
            if (parameter.default_argument.empty()) break;
            arguments.push_back(with_names_replaced(parameter.default_argument, names, values));
        }
        names.push_back(parameter.name);
        values.push_back(arguments[index]);
    }
    return arguments;
}

// What is wrong with `count` template arguments of `trait`, its defaults
// among them; empty if nothing.
auto argument_error(const trait_info& trait, std::size_t count) -> std::string {
    const auto expected = trait.parameters.size();
    if (count == expected) return {};
    if (expected == 0) return "the trait '" + trait.name + "' takes no template arguments";
    const auto has_defaults = std::ranges::any_of(trait.parameters, [](const trait_parameter& value) {
        return !value.default_argument.empty();
    });
    return "the trait '" + trait.name + "' takes " + (has_defaults ? "at most " : "") + std::to_string(expected) +
        " template argument" + (expected == 1 ? "" : "s") + ", as in '" + trait.described() + "'";
}

// Whether an expression applies the operator function `name` to its object
// and `operands` others.
auto is_applied_to(std::string_view name, std::size_t operands) -> bool {
    const auto symbol = name.substr(std::string_view{"operator"}.size());
    if (symbol == "()" || symbol == "[]") return true;
    if (symbol == "->") return false;
    if (symbol == "!" || symbol == "~" || symbol == "++" || symbol == "--") return operands == 0;
    return operands == 1 || (operands == 0 && (symbol == "+" || symbol == "-" || symbol == "*"));
}

// The functions that the trait `type`, `trait` when named elsewhere, declares,
// or nothing after a diagnostic.
auto declared_functions(const ir_declaration& type, const trait_instance& trait,
                        std::vector<diagnostic>& diagnostics)
    -> std::optional<std::vector<trait_function>> {
    const auto error = [&](const source_span& span, std::string code, std::string message) {
        add_error(diagnostics, span, std::move(code), std::move(message));
    };
    auto failed = false;
    auto functions = std::vector<trait_function>{};
    const auto check_name = [&](const std::string& name, const source_span& span) {
        if (name != associated_type::self_name) return;
        error(span, trait_generated_name_code, "'Self' names the type that implements the trait; "
              "rename this declaration");
        failed = true;
    };
    for (const auto& value : type.template_parameters) {
        check_name(value.name, value.name_span);
        if (!value.is_variadic && value.constraint.empty()) continue;
        error(value.name_span, "trait-template-parameter", "a template parameter of a trait cannot "
              "be a pack, and its constraint cannot use '&' or '|', or name the "
              "parameter itself or a later one");
        failed = true;
    }
    for (const auto& member : type.members) {
        if (member.is_generated || is_required_trait(member)) continue;
        check_name(member.name, member.span);
        if (is_associated_type(member)) {
            if (member.template_parameters.empty() && member.metafunctions.empty() && !member.is_final) continue;
            error(member.span, trait_member_kind_code, "an associated type of a trait cannot be a "
                  "template or 'final', or have metafunctions");
            failed = true;
            continue;
        }
        if (is_associated_constant(member) && member.template_parameters.empty()) {
            auto constant = trait_function{};
            constant.name = member.name;
            constant.is_static = true;
            constant.is_constant = true;
            constant.is_provided = !member.alias.empty();
            constant.return_type = member.type.kind == type_kind::constant ? member.type.children.front() : member.type;
            constant.trait = trait;
            constant.index = functions.size();
            if (std::ranges::find(functions, constant.name, &trait_function::name) != functions.end()) {
                error(member.span, trait_function_conflict_code, "the trait '" + type.name +
                      "' has another declaration of '" + constant.name + "'");
                failed = true;
            }
            functions.push_back(std::move(constant));
            continue;
        }
        if (member.kind != declaration_kind::function) {
            error(member.span, trait_member_kind_code, "a trait may only declare functions, "
                  "associated types, as in 'Item: type;', constants, as in 'size: const int;', "
                  "and the traits it requires, as in 'this: Shape;'");
            failed = true;
            continue;
        }
        if (!member.contracts.empty()) {
            error(member.span, "trait-function-contract", "a trait function cannot have contracts");
            failed = true;
        }
        const auto* self = receiver(member);
        if (self != nullptr && self->passing != passing_style::in && self->passing != passing_style::inout) {
            error(member.span, "trait-function-this",
                  "a trait function must take 'this' or 'inout this', or no 'this'");
            failed = true;
            continue;
        }
        const auto is_operator = is_operator_name(member.name);
        const auto is_unsupported = std::ranges::any_of(member.template_parameters, [](const template_parameter& value) {
            return value.is_variadic || value.has_default() || !value.constraint.empty();
        });
        if (is_unsupported || (is_operator && !member.template_parameters.empty()) || !member.requires_clause.empty() ||
            member.name == "operator=" || (is_operator && self == nullptr)) {
            error(member.span, trait_function_form_code, !member.requires_clause.empty()
                ? "a trait function cannot have a requires clause; bound its template parameters, as in '<T: Show>'"
                : is_operator && !member.template_parameters.empty() ? "an operator function of a trait cannot be a template"
                : is_unsupported ? "a template parameter of a trait function cannot be a pack or have a default, and its "
                  "constraint cannot use '&' or '|', or name the parameter itself or a later one"
                : member.name == "operator=" ? "a trait cannot have constructors, assignments or a destructor"
                : "an operator function of a trait takes 'this'");
            failed = true;
            continue;
        }
        auto function = trait_function{};
        function.name = member.name;
        function.is_provided = !member.body.empty() || member.function_statements;
        for (const auto& value : member.template_parameters) {
            function.template_parameters.push_back({value.name, value.type.text, {}});
        }
        function.trait = trait;
        function.index = functions.size();
        function.is_static = self == nullptr;
        function.is_inout = self != nullptr && self->passing == passing_style::inout;
        const auto form = return_form_of(member);
        if ((form == return_form::declared && member.named_returns.empty()) ||
            form == return_form::declared_forwarding) {
            function.returns_forward = form == return_form::declared_forwarding;
            if (!member.type.is_void()) function.return_type = member.type;
        }
        else if (form != return_form::implicit_void) {
            error(member.span, "trait-deduced-return",
                  "a trait function must return void, or declare its return type with '-> T' "
                  "or '-> forward T'");
            failed = true;
            continue;
        }
        for (auto index = std::size_t{function.is_static ? 0U : 1U}; index < member.parameters.size(); ++index) {
            const auto& parameter = member.parameters[index];
            if (parameter.type.is_wildcard() || parameter.is_variadic ||
                parameter.passing == passing_style::forward) {
                error(parameter.name_span, "trait-generic-parameter", parameter.name == "that"
                      ? "a trait function has no 'that'; declare a parameter of the implementing "
                        "type, as in 'other: Self'"
                      : "a trait function parameter must have a declared type and cannot be "
                        "'forward'");
                failed = true;
                continue;
            }
            if (!parameter.default_value.empty()) {
                error(parameter.name_span, "trait-default-argument",
                      "a trait function parameter cannot have a default argument");
                failed = true;
            }
            function.parameters.push_back({parameter.passing, parameter.type});
        }
        if (is_operator && !is_applied_to(function.name, member.parameters.size() - 1)) {
            error(member.span, trait_function_form_code, "no expression calls this '" + function.name +
                  "', which has the wrong number of operands");
            failed = true;
        }
        const auto same = std::ranges::find(functions, function.name, &trait_function::name);
        if (same != functions.end() && same->is_constant) {
            error(member.span, trait_function_conflict_code, "the trait '" + type.name +
                  "' has another declaration of '" + function.name + "'");
            failed = true;
        }
        else if (same != functions.end() && same->is_static != function.is_static) {
            error(member.span, trait_function_conflict_code, "the trait '" + type.name + "' has a function '" +
                  function.name + "' that takes 'this' and another that does not");
            failed = true;
        }
        functions.push_back(std::move(function));
    }
    if (failed) return std::nullopt;
    return functions;
}

// `function` with `replaced(text)` for the text of each of its types.
template <typename Replaced>
auto with_types(trait_function function, const Replaced& replaced) -> trait_function {
    const auto replace = [&](type_id& type) {
        if (type.empty()) return;
        const auto has_type_marker = type.has_type_marker;
        type = parse_type(replaced(type.text), {}, type.grammar);
        type.has_type_marker = has_type_marker;
    };
    replace(function.return_type);
    for (auto& value : function.parameters) replace(value.type);
    for (auto& value : function.template_parameters) value.type = replaced(value.type);
    return function;
}

// `H: Hasher, N: int` for a generic function.
auto template_head(const trait_function& function) -> std::string {
    auto result = std::string{};
    for (const auto& value : function.template_parameters) {
        result += (result.empty() ? "" : ", ") + value.name + (value.type.empty() ? "" : ": " + value.type);
    }
    return result;
}

// `<H, N>` for a generic function, else nothing.
auto template_arguments(const trait_function& function) -> std::string {
    auto names = std::vector<std::string>{};
    for (const auto& value : function.template_parameters) names.push_back(value.name);
    return names.empty() ? "" : "<" + joined_arguments(names) + ">";
}

// `text` in Cpp1, `name<H, N>` after `::` or `.` for a generic function.
auto cpp1_member(const trait_function& function, const std::string& name) -> std::string {
    return function.is_generic() ? "template " + name + template_arguments(function) : name;
}

// `<H: Hasher> ` before the parameters of a generic function.
auto template_prefix(const trait_function& function) -> std::string {
    return function.is_generic() ? "<" + template_head(function) + "> " : "";
}

// The alias, in `Trait_types` of the trait declaring `function`, of the type of
// its parameter `index`, or of its result without one. It names the type in any
// scope.
auto type_alias(const trait_function& function, std::optional<std::size_t> index = {})
    -> std::string {
    return std::string{generated_name_prefix} + "type_" + std::to_string(function.index) + "_" +
        (index ? std::to_string(*index) : "result");
}

// `function` with its types named by their aliases in the instance `scope` of
// `Trait_types`.
auto with_aliases_of(trait_function function, const std::string& scope) -> trait_function {
    if (!function.return_type.empty()) {
        function.return_type = parse_type(scope + "::" + type_alias(function));
    }
    for (auto index = std::size_t{0}; index < function.parameters.size(); ++index) {
        function.parameters[index].type = parse_type(scope + "::" + type_alias(function, index));
    }
    return function;
}

// `arguments`, then `name(value)` for each of `associated`.
template <typename Name>
auto with_names(std::vector<std::string> arguments, const std::vector<associated_type>& associated,
                const Name& name) -> std::vector<std::string> {
    for (const auto& value : associated) arguments.push_back(name(value));
    return arguments;
}

// `function` with its types named by their aliases, as another scope names
// them, where `name` names an associated type.
template <typename Name>
auto with_type_aliases(const trait_function& function, const Name& name) -> trait_function {
    if (function.is_generic()) {
        auto names = std::vector<std::string>{};
        auto types = std::vector<std::string>{};
        for (const auto& value : function.associated) {
            names.push_back(value.name);
            types.push_back(name(value));
        }
        return with_types(function, [&](const std::string& text) { return with_names_replaced(text, names, types); });
    }
    const auto arguments = with_names(function.trait.arguments, function.associated, name);
    return with_aliases_of(function, (arguments.empty() ? "" : "type ") +
        template_instance(trait_names::types(function.trait.name), {}, arguments));
}

// `Item` where the scope declares the associated type `Item`.
auto declared_name(const associated_type& value) -> std::string {
    return value.name;
}

// `text`, in which `type` names those of its associated types that it names.
auto with_associated_types(const std::string& text, const std::vector<associated_type>& associated,
                           const std::string& type) -> std::string {
    auto names = std::vector<std::string>{};
    auto types = std::vector<std::string>{};
    for (const auto& value : associated) {
        if (!detail::names_word(text, value.name)) continue;
        names.push_back(value.name);
        // The arguments of its trait may name others, as in `this: Add<Self>;`.
        auto others = associated;
        std::erase_if(others, [&](const associated_type& other) { return other.name == value.name; });
        auto resolved = value;
        for (auto& argument : resolved.trait.arguments) argument = with_associated_types(argument, others, type);
        types.push_back(trait_names::member_of(resolved, type));
    }
    return names.empty() ? text : with_names_replaced(text, names, types);
}

auto with_associated_types(std::vector<std::string> texts, const std::vector<associated_type>& associated,
                           const std::string& type) -> std::vector<std::string> {
    for (auto& text : texts) text = with_associated_types(text, associated, type);
    return texts;
}

// The declarations of the names of `associated`, those of `type`.
auto associated_aliases(const std::vector<associated_type>& associated, const std::string& type)
    -> std::string {
    auto result = std::string{};
    for (const auto& value : associated) {
        result += "    " + value.name + ": type == " + with_associated_types(value.name, associated, type) + ";\n";
    }
    return result;
}

auto default_name(const trait_function& function) -> std::string {
    return std::string{generated_name_prefix} + "default_" + std::to_string(function.index);
}

// `::geo::Shape_calls<T>::name(object, arguments...)`.
auto call_of(const trait_function& function, const std::string& type, const std::string& name,
             const std::string& object) -> std::string {
    return template_instance(trait_names::calls(function.trait.name), type, function.trait.arguments) +
        "::" + name + "(" + after_object(function, object, argument_list(function)) + ")";
}

auto calls_name(const trait_function& function) -> std::string {
    return std::string{generated_name_prefix} + "call_" + std::to_string(function.index);
}

// The functions of `Trait_calls` that tell whether a type has `function`
// itself, and whether an `@impl<Trait, Type>` has it.
auto member_name(const trait_function& function) -> std::string {
    return std::string{generated_name_prefix} + "member_" + std::to_string(function.index);
}
auto external_name(const trait_function& function) -> std::string {
    return std::string{generated_name_prefix} + "external_" + std::to_string(function.index);
}

// Whether a type's function, `name` with `operands` parameters other than its
// object, is for `function`: that of its name, for an operator with as many
// operands, as `-a` and `a - b` are two.
auto is_named_by(const trait_function& function, std::string_view name, std::size_t operands) -> bool {
    return function.name == name && (!is_operator_name(name) || function.parameters.size() == operands);
}
auto is_named_by(const trait_function& function, const ir_declaration& member) -> bool {
    const auto takes_object = member.kind == declaration_kind::function && !member.parameters.empty();
    return is_named_by(function, member.name, member.parameters.size() - (takes_object ? 1 : 0));
}

// Whether an operator function named `name` can only be a member in Cpp1.
auto is_member_operator(std::string_view name) -> bool {
    return name == "operator[]" || name == "operator()";
}

// The name in an `@impl<Trait, Type>` of its function `name`: a static member
// function in Cpp1, which no operator function can be.
auto implementation_name(const std::string& name) -> std::string {
    return is_operator_name(name) ? trait_names::implementation_operator(name) : name;
}

// The operator of `function` in a Cpp1 expression, applied to `__cpp2_self`
// and `arguments`.
auto operator_expression(const trait_function& function, const std::string& arguments) -> std::string {
    const auto object = std::string{trait_names::object};
    const auto symbol = function.name.substr(std::string_view{"operator"}.size());
    if (symbol == "()") return object + "(" + arguments + ")";
    if (symbol == "[]") return object + "[" + arguments + "]";
    return function.parameters.empty() ? symbol + object : object + " " + symbol + " " + arguments;
}

auto bound_name(const associated_type& value) -> std::string {
    return std::string{generated_name_prefix} + "bound_" + value.name;
}

// The arguments of a call in Cpp1 passing each parameter of `function` on.
auto cpp1_arguments(const trait_function& function) -> std::string {
    auto result = std::string{};
    for (auto index = std::size_t{0}; index < function.parameters.size(); ++index) {
        const auto passing = function.parameters[index].passing;
        const auto argument = argument_name(index);
        result += (index == 0 ? "" : ", ") +
            (passing == passing_style::out ? "cpp2::impl::out(&" + argument + ")"
             : passing == passing_style::copy || passing == passing_style::move
                 ? "cpp2::move(" + argument + ")" : argument);
    }
    return result;
}

// The functions among `functions`, or the associated types among them, that
// the trait `trait` declares itself.
template <typename Value>
auto own_of(const std::vector<Value>& values, const std::string& trait) -> std::vector<Value> {
    auto result = values;
    std::erase_if(result, [&](const Value& value) { return value.trait.name != trait; });
    return result;
}

// A forwarded result of `function` is an lvalue, const for a function that
// takes `this`, as a member function returning `forward` returns it.
auto forwarded_type(const trait_function& function) -> std::string {
    return function.is_inout || function.is_static ? cpp2_text(function.return_type)
        : "std::add_const_t<" + argument_text(function.return_type) + ">";
}

// `: (inout __cpp2_self: __cpp2_T, ...) -> T`, for a function of `Trait_calls`
// or `Trait_functions`.
auto self_signature(const trait_function& function) -> std::string {
    return "(" + after_object(function, std::string{function.is_inout ? "inout" : "in_ref"} +
        " __cpp2_self: __cpp2_T", parameter_list(function, true)) + ")" +
        (function.returns_forward ? " -> forward " + forwarded_type(function) : return_list(function));
}

// Whether bodies are checked against the archetype of `trait`: it satisfies the
// bound of each associated type, and there is no constant, whose value a body
// may need to compile.
auto has_archetypes(const trait_info& trait) -> bool {
    return std::ranges::none_of(trait.functions, &trait_function::is_constant) &&
        std::ranges::all_of(trait.associated, [](const associated_type& value) {
        return value.bound.name.empty() || value.is_bounded_by_trait;
    });
}

// Generates the declarations of the trait `Trait`. The template parameters of
// a generic trait, `Into: @trait <T> type`, are also those of each, after the
// implementing type `__cpp2_T`, as in `Into_calls<__cpp2_T, T>`.
class trait_generator final {
public:
    trait_generator(const trait_info& trait, expression_grammar grammar)
        : trait_{trait}, grammar_{grammar}, name_{trait.name}, arguments_{trait.arguments()},
          functions_{own_of(trait.functions, trait.qualified_name)},
          associated_{own_of(trait.associated, trait.qualified_name)} {
        for (const auto& value : trait.parameters) {
            parameters_ += (parameters_.empty() ? "" : ", ") + value.name +
                (value.type.empty() ? "" : ": " + value.type);
        }
    }

    [[nodiscard]] auto functions() const -> const std::vector<trait_function>& { return functions_; }

    // The names that the trait declares in its scope.
    [[nodiscard]] auto names() const -> std::vector<std::string> {
        auto result = std::vector{trait_names::implemented(name_), trait_names::types(name_), trait_names::calls(name_),
                                  trait_names::functions(name_), trait_names::defaults(name_), trait_names::archetype(name_)};
        if (trait_.not_dyn().empty()) result.push_back(trait_names::dyn(name_));
        if (is_generic()) result.insert(result.end(), {trait_names::any(name_), trait_names::only(name_)});
        for (const auto& value : trait_.parameters) {
            if (is_opaque(value)) result.push_back(trait_names::member(name_, value.name));
        }
        if (has_opaque()) result.push_back(trait_names::opaque(name_));
        for (const auto& value : associated_) {
            result.push_back(trait_names::member(name_, value.name));
            if (value.has_default) result.push_back(trait_names::default_type(name_, value.name));
        }
        return result;
    }

    // `Trait_implemented: <T> concept`, whether an `@impl` of the trait for `T`
    // is declared, and `Trait_Item: <T> type` for each associated type `Item`,
    // the type it is for a `T` that implements the trait. For a generic trait,
    // each implementation takes `Trait_any` too, so that `Trait_only` is
    // `Trait_calls` of the only one for `T`, and no type where several are
    // declared.
    [[nodiscard]] auto implementations() const -> std::string {
        auto result = trait_names::implemented(name_) + ": " + parameters(implementer) + " concept = requires (" +
            archetype() + " const* __cpp2_trait, " + type_pointer + " __cpp2_type) "
            "{ __cpp2_implements(__cpp2_trait, __cpp2_type, 0); };\n";
        for (const auto& value : associated_) {
            result += trait_names::member(name_, value.name) + ": " + parameters(implementer) + " type == type " +
                implementation("std::declval<" + archetype() + " const*>()",
                               "std::declval<" + std::string{type_pointer} + ">()") + "::" +
                value.name + ";\n";
        }
        if (has_opaque()) result += trait_names::opaque(name_) + ": @cpp1_rule_of_zero type = { }\n";
        if (!is_generic()) return result;
        for (const auto& value : trait_.parameters) {
            if (is_opaque(value)) result += trait_names::member(name_, value.name) + ": @cpp1_rule_of_zero type = { }\n";
        }
        const auto any = trait_names::any(name_);
        return result + any + ": @cpp1_rule_of_zero type = { }\n" + trait_names::only(name_) +
            ": <__cpp2_T> type == std::tuple_element_t<1, type decltype(__cpp2_implements("
            "std::declval<" + any + " const*>(), std::declval<" + type_pointer + ">(), 0))::type>;\n";
    }

    // `Trait_default_Item: <T> type`, the type `text` that the associated type
    // `Item` is where an implementation for `T` does not declare it.
    [[nodiscard]] auto default_type(const std::string& name, const std::string& text) const -> std::string {
        return trait_names::default_type(name_, name) + ": " + parameters(implementer) + " type == " +
            with_names_replaced(text, {std::string{associated_type::self_name}}, {implementer}) + ";\n";
    }

    // `Trait_types`, whose aliases name the types of the functions the trait
    // declares, a template for the trait's associated types.
    [[nodiscard]] auto types() const -> std::string {
        const auto [parameters, aliases] = associated_parameters();
        auto result = trait_names::types(name_) + ": @cpp1_rule_of_zero" + parameters + " type = {\n" + aliases;
        for (const auto& function : functions_) {
            if (function.is_generic()) continue;
            if (!function.return_type.empty()) {
                result += "    " + type_alias(function) + ": type == " + cpp2_text(function.return_type) + ";\n";
            }
            for (auto index = std::size_t{0}; index < function.parameters.size(); ++index) {
                result += "    " + type_alias(function, index) + ": type == " +
                    cpp2_text(function.parameters[index].type) + ";\n";
            }
        }
        return result + "}\n";
    }

    // `Trait_calls: <T> type`, by which the trait's functions are called on a `T`:
    // `__cpp2_bound_Item()` is whether the associated type `Item` satisfies its
    // bound, `__cpp2_member_i()` whether `T` has the function `i` as a member,
    // `__cpp2_external_i()` whether its `@impl<Trait, T>` has it, which goes
    // first, `__cpp2_has_i()` whether the one used is as the trait declares it,
    // `__cpp2_call_i` calls it, and
    // `__cpp2_default_i` calls the body the trait provides for the function `i`.
    [[nodiscard]] auto calls() const -> std::string {
        const auto pointers = archetype() + " const* __cpp2_trait, " + type_pointer + " __cpp2_type";
        auto satisfied = std::string{};
        auto members = associated_aliases(trait_.associated, implementer);
        if (is_generic()) {
            members += "    __cpp2_types: type == " +
                template_instance(trait_names::types(name_), {}, with_names(arguments_, trait_.associated, declared_name)) +
                ";\n";
            for (const auto& value : trait_.parameters) {
                if (value.type.empty()) members += "    " + argument_alias(value) + ": type == " + value.name + ";\n";
            }
        }
        for (const auto& value : associated_) {
            if (value.bound.name.empty()) continue;
            const auto bound = bound_name(value) + "()";
            satisfied += (satisfied.empty() ? "" : " && ") + bound;
            members += "    " + bound_name(value) + ": () -> bool == " + bound_of(value) + ";\n";
        }
        for (const auto& function : functions_) {
            auto parameters = std::string{};
            for (auto index = std::size_t{0}; index < function.parameters.size(); ++index) {
                const auto& [passing, type] = function.parameters[index];
                parameters += (index == 0 ? "" : ", ") + cpp1_parameter(type, passing, index);
            }
            parameters = after_object(function, std::string{implementer} + (function.is_inout ? "& " : " const& ") +
                                                    trait_names::object, parameters);
            const auto arguments = argument_list(function);
            if (function.is_constant) {
                const auto has = trait_names::has(function.index);
                satisfied += (satisfied.empty() ? "" : " && ") + has + "()";
                // `constant_condition` is the body of the first three, and `call_body` that of the last.
                for (const auto& name : {member_name(function), external_name(function), has}) {
                    members += "    " + name + ": () -> bool == { return false; }\n";
                }
                members += "    " + calls_name(function) + ": () -> " + cpp2_text(function.return_type) + " == { std::abort(); }\n";
                continue;
            }
            if (function.is_generic()) {
                const auto has = trait_names::has(function.index);
                satisfied += (satisfied.empty() ? "" : " && ") + has + "()";
                // `generic_condition` is the body of the first three.
                for (const auto& name : {member_name(function), external_name(function), has}) {
                    members += "    " + name + ": () -> bool == { return false; }\n";
                }
                members += "    " + calls_name(function) + ": " + template_prefix(function) + self_signature(function) +
                    " = { std::abort(); }\n";
                if (function.is_provided) {
                    members += "    " + default_name(function) + ": " + template_prefix(function) + self_signature(function) +
                        " = { std::abort(); }\n";
                }
                continue;
            }
            // `requires (parameters) { `, or without any.
            const auto requires_ = [](const std::string& values) {
                return "requires " + (values.empty() ? "" : "(" + values + ") ") + "{ ";
            };
            const auto requirement = [&](const std::string& call) {
                return function.return_type.empty() ? call + ";"
                    : function.returns_forward
                    ? "{ (" + call + ")& } -> std::convertible_to<std::add_pointer_t<" +
                          (function.is_inout || function.is_static ? argument_text(function.return_type)
                                                                   : forwarded_type(function)) + ">>;"
                    : "{ " + call + " } -> std::convertible_to<" + argument_text(function.return_type) + ">;";
            };
            const auto member = (function.is_static ? "__cpp2_T::" : "__cpp2_self..") + function.name +
                "(" + arguments + ")";
            const auto is_operator = is_operator_name(function.name);
            const auto external = implementation("__cpp2_trait", "__cpp2_type") + "::" + implementation_name(function.name) +
                "(" + after_object(function, trait_names::object, arguments) + ")";
            const auto with_pointers = pointers + (parameters.empty() ? "" : ", ") + parameters;
            const auto index = std::to_string(function.index);
            const auto has = trait_names::has(function.index);
            satisfied += (satisfied.empty() ? "" : " && ") + has + "()";
            // `operator_condition` is the body for an operator.
            members += "    " + member_name(function) + ": () -> bool == " +
                (is_operator ? "{ return false; }\n" : requires_(parameters) + member + "; };\n") +
                "    " + external_name(function) + ": () -> bool == " + requires_(with_pointers) + external + "; };\n"
                "    " + has + ": () -> bool == " + requires_(with_pointers) +
                requirement(external) + " } || (!" + external_name(function) + "() && " +
                (is_operator ? member_name(function) + "()" : requires_(parameters) + requirement(member) + " }") + ");\n"
                "    " + calls_name(function) + ": " + self_signature(function) +
                " = { std::abort(); }\n";
            if (!function.is_provided) continue;
            members += "    " + default_name(function) + ": " + self_signature(function) +
                " = { std::abort(); }\n";
        }
        return trait_names::calls(name_) + ": " + parameters(implementer) + " type = {\n" + members +
            "    __cpp2_satisfied: () -> bool == " + (satisfied.empty() ? "true" : satisfied) +
            ";\n}\n";
    }

    // The concept `Trait`.
    [[nodiscard]] auto concept_declaration() const -> std::string {
        auto condition = instance(trait_names::implemented(name_), implementer);
        for (const auto& value : trait_.parameters) {
            if (!value.bound.name.empty()) {
                condition += " && " + template_instance(value.bound.name, value.name,
                    with_associated_types(value.bound.arguments, trait_.associated, implementer));
            }
        }
        for (const auto& value : trait_.required) {
            condition += " && " + template_instance(value.name, implementer,
                with_associated_types(value.arguments, trait_.associated, implementer));
        }
        auto declared = std::string{};
        for (const auto& value : trait_.parameters) {
            declared += (declared.empty() ? "" : ", ") + value.name +
                (value.type.empty() ? value.default_argument.empty() ? "" : ": type" : ": " + value.type) +
                (value.default_argument.empty() ? "" : " = " + with_names_replaced(value.default_argument,
                    {std::string{associated_type::self_name}}, {implementer}));
        }
        return name_ + ": " + template_instance({}, implementer, declared) + " concept = " + condition + " && " +
            instance(trait_names::calls(name_), implementer) + "::__cpp2_satisfied();";
    }

    // `Trait_functions`, a namespace of the functions the trait declares, each a
    // template for the types implementing it, which a call `x.f()`, or `T::f()` of
    // one without `this`, calls where the trait is in scope. Each function of a
    // generic trait is several: that of the only implementation for the type of
    // `x`; that of `Trait<T>`, called as `x.f<T>()`; and that of the
    // implementation for the types of the arguments. The implementing type is the
    // first template parameter of one without `this`, `f<X, T>()`.
    [[nodiscard]] auto function_templates() const -> std::string {
        auto result = trait_names::functions(name_) + ": namespace = {\n";
        const auto add = [&](const trait_function& function, const std::string& parameters,
                             const std::string& condition, const std::string& call) {
            result += "    " + function.name + ": <" + parameters + "> " + self_signature(function) +
                (condition.empty() ? "" : " requires " + condition) + body(function, call);
        };
        for (const auto& function : functions_) {
            if (function.is_constant) {
                result += "    " + function.name + ": " + parameters(implementer) + " " +
                    constant(with_type_aliases(function, [&](const associated_type& value) {
                        return with_associated_types(value.name, trait_.associated, implementer);
                    }), implementer);
                continue;
            }
            if (is_operator_name(function.name)) continue;
            const auto aliased = with_type_aliases(function, [&](const associated_type& value) {
                return with_associated_types(value.name, trait_.associated, implementer);
            });
            if (function.is_generic()) {
                result += generic_templates(function, aliased);
                continue;
            }
            const auto call = call_of(function, implementer, calls_name(function), trait_names::object);
            const auto implemented = template_instance(trait_names::implemented(trait_.qualified_name), implementer, arguments_);
            if (!is_generic()) {
                add(aliased, implementer, implemented, call);
                continue;
            }
            const auto only = trait_names::only(trait_.qualified_name) + "<__cpp2_T>";
            const auto all_parameters = function.is_static ? "__cpp2_T, " + parameters_ : parameters_ + ", __cpp2_T";
            add(with_aliases_of(function, "type " + only + "::__cpp2_types"), implementer, {},
                only + "::" + calls_name(function) + "(" +
                    after_object(function, trait_names::object, argument_list(function)) + ")");
            const auto has_only = "requires (" + trait_names::any(trait_.qualified_name) + " const* __cpp2_trait, " + type_pointer +
                " __cpp2_type) { __cpp2_implements(__cpp2_trait, __cpp2_type, 0); }";
            const auto deduced = with_deduced_types(function, aliased);
            add(aliased, all_parameters, implemented + (deduced ? " && " + has_only : ""), call);
            if (deduced) add(*deduced, all_parameters, implemented + " && !" + has_only, call);
        }
        return result + "}\n";
    }

    // `function_templates` of the generic function `function`, which is `named`
    // with the associated types of `__cpp2_T`. The template arguments of a call
    // are those of the trait, then its own.
    [[nodiscard]] auto generic_templates(const trait_function& function, const trait_function& named) const -> std::string {
        const auto name = calls_name(function) + template_arguments(function);
        const auto declared = [&](const trait_function& value, const std::string& parameters, const std::string& condition,
                                  const std::string& call) {
            return "    " + function.name + ": <" + parameters + "> " + self_signature(value) +
                (condition.empty() ? "" : " requires " + condition) + body(function, call);
        };
        const auto head = [&](const std::string& before) {
            const auto own = (before.empty() ? "" : before + ", ") + template_head(named);
            return function.is_static ? "__cpp2_T, " + own : own + ", __cpp2_T";
        };
        const auto implemented = template_instance(trait_names::implemented(trait_.qualified_name), implementer, arguments_);
        const auto all = declared(named, head(parameters_), implemented, call_of(function, implementer, name, trait_names::object));
        // Whether the types of a call's arguments tell those of the trait.
        const auto is_deduced = std::ranges::all_of(trait_.parameters, [&](const trait_parameter& parameter) {
            return std::ranges::any_of(function.parameters, [&](const trait_function::parameter& value) {
                return detail::names_word(value.type.text, parameter.name);
            });
        });
        if (is_deduced || !std::ranges::all_of(trait_.parameters, [](const trait_parameter& value) { return value.type.empty(); })) {
            return all;
        }
        const auto only = trait_names::only(trait_.qualified_name) + "<__cpp2_T>";
        auto types = std::vector<std::string>{};
        for (const auto& value : trait_.parameters) types.push_back("type " + only + "::" + argument_alias(value));
        return all + declared(with_types(named, [&](const std::string& text) {
            return with_names_replaced(text, arguments_, types);
        }), head({}), {}, only + "::" + name + "(" + after_object(function, trait_names::object, argument_list(function)) + ")");
    }

    // An operator function for each operator that the trait declares and an
    // `@impl<Trait, Type>` may implement, which applies it to such a type. That
    // of a generic trait uses the implementation for the type of its operand,
    // or else the only one.
    [[nodiscard]] auto operator_templates() const -> std::string {
        auto result = std::string{};
        for (const auto& function : functions_) {
            if (!is_operator_name(function.name) || is_member_operator(function.name)) continue;
            const auto aliased = with_type_aliases(function, [&](const associated_type& value) {
                return with_associated_types(value.name, trait_.associated, implementer);
            });
            const auto deduced = with_deduced_types(function, aliased);
            const auto only = trait_names::only(trait_.qualified_name) + "<__cpp2_T>";
            const auto calls = deduced ? template_instance(trait_names::calls(trait_.qualified_name), implementer, arguments_)
                                       : only;
            const auto declared = deduced ? *deduced : with_aliases_of(function, "type " + only + "::__cpp2_types");
            result += function.name + ": " + (deduced ? parameters(implementer) : "<__cpp2_T>") + " " +
                self_signature(declared) + " requires " + (deduced
                    ? template_instance(trait_names::implemented(trait_.qualified_name), implementer, arguments_) + " && " : "") +
                calls + "::" + external_name(function) + "()" +
                body(function, calls + "::" + calls_name(function) + "(" +
                    after_object(function, trait_names::object, argument_list(function)) + ")");
        }
        return result;
    }

    // `Trait_defaults: <T> type`, whose members are the trait's functions, called
    // on an object of type `T`, or const `T` for those taking `this`, and the
    // bodies the trait provides, which find the trait's functions as members.
    [[nodiscard]] auto defaults() const -> std::string {
        auto result = trait_names::defaults(name_) + ": @struct " + parameters(implementer) + " type = {\n" +
            associated_aliases(trait_.associated, "std::remove_const_t<__cpp2_T>") +
            // The bodies may name `Self` where no declaration does.
            (std::ranges::any_of(trait_.associated, &associated_type::is_self) ? ""
                : "    Self: type == std::remove_const_t<__cpp2_T>;\n") +
            "    __cpp2_object: cpp1_ref<__cpp2_T>;\n";
        for (const auto& function : trait_.functions) {
            if (function.is_constant) {
                result += "    " + function.name + ": " + constant(function, "std::remove_const_t<__cpp2_T>");
                continue;
            }
            result += "    " + function.name + ": " + template_prefix(function) + signature(function, "", true) +
                body(function, call_of(function, "std::remove_const_t<__cpp2_T>",
                                       calls_name(function) + template_arguments(function), "__cpp2_object"));
        }
        return result + "}\n";
    }

    // The Cpp1 body of the function `name` of `Trait_calls` for a constant:
    // whether a `T` has it as a member, `__cpp2_member_i`, whether its
    // `@impl<Trait, T>` has it, `__cpp2_external_i`, or whether the one used is a
    // constant of its type, `__cpp2_has_i`.
    [[nodiscard]] auto constant_condition(const trait_function& function, const std::string& name) const -> std::string {
        const auto type = cpp1_type(argument_text(function.return_type), grammar_);
        const auto declares = [&](const std::string& scope) {
            return "requires { " + scope + "::" + cpp1_identifier(function.name) + "; }";
        };
        const auto is_valid = [&](const std::string& scope) {
            const auto value = scope + "::" + cpp1_identifier(function.name);
            return "requires { requires std::convertible_to<decltype((" + value + ")), " + type +
                ">; typename std::bool_constant<(static_cast<void>(" + type + "(" + value + ")), true)>; }";
        };
        if (name == member_name(function)) return "{ return " + declares(implementer) + "; }";
        if (name == external_name(function)) return "{ return " + declares(cpp1_implementation()) + "; }";
        return "{ if constexpr (" + external_name(function) + "()) return " + is_valid(cpp1_implementation()) +
            "; else if constexpr (" + member_name(function) + "()) return " + is_valid(implementer) + "; else return " +
            (function.is_provided ? "true" : "false") + "; }";
    }

    // The Cpp1 body of `__cpp2_call_i`.
    [[nodiscard]] auto call_body(const trait_function& function) const -> std::string {
        const auto arguments = cpp1_arguments(function);
        const auto name = cpp1_identifier(implementation_name(function.name));
        const auto statement = [&](const std::string& call) {
            return function.return_type.empty() ? "static_cast<void>(" + call + ");"
                                                : "return " + call + ";";
        };
        const auto has = trait_names::has(function.index) + "()";
        if (function.is_constant) {
            return "{ if constexpr (!" + has + ") { static_assert(" + has +
                ", \"this type does not have the constant '" + function.name + "' of the trait '" + name_ +
                "'\"); } else if constexpr (" + external_name(function) + "()) { return " + cpp1_implementation() + "::" + name +
                "; } else if constexpr (" + member_name(function) + "()) { return __cpp2_T::" + name + "; }" +
                (function.is_provided ? " else { return " + cpp1_instance({trait_names::defaults(name_), arguments_}, grammar_,
                    implementer) + "::" + default_name(function) + "; }" : "") + " }";
        }
        if (function.is_generic()) {
            const auto called = "::" + cpp1_member(function, name) + "(" + after_object(function, trait_names::object, arguments) + ")";
            return "{ if constexpr (" + external_name(function) + "()) { " + statement(cpp1_implementation() + called) +
                " } else if constexpr (" + member_name(function) + (function.is_provided ? "()) { " : "() || true) { ") +
                statement((function.is_static ? "__cpp2_T::" : "__cpp2_self.") + cpp1_member(function, name) + "(" + arguments + ")") +
                " }" + (function.is_provided ? " else { " + statement(default_name(function) + template_arguments(function) + "(" + after_object(function, trait_names::object, arguments) + ")") + " }" : "") + " }";
        }
        const auto implementing = implementation(
            "std::declval<" + cpp1_instance({trait_names::archetype(name_), arguments_}, grammar_) + " const*>()",
            "std::declval<std::remove_cvref_t<__cpp2_T> const*>()");
        return "{ if constexpr (!" + has + ") { static_assert(" + has +
            ", \"this type does not have the function '" + function.name + "' of the trait '" + name_ +
            "'\"); } else if constexpr (" + external_name(function) + "()) { " +
            statement((is_generic() ? cpp1_type(implementing, grammar_) : implementing) +
                      "::" + name + "(" + after_object(function, trait_names::object, arguments) + ")") +
            " } else { " + statement(is_operator_name(function.name) ? operator_expression(function, arguments)
                : (function.is_static ? "__cpp2_T::" : "__cpp2_self.") + name + "(" + arguments + ")") +
            " } }";
    }

    // `constant_condition` for a generic function: whether a `T` has a function
    // of the name that takes the archetypes of its template parameters, or any
    // where one has none.
    [[nodiscard]] auto generic_condition(const trait_function& function, const std::string& name) const -> std::string {
        if (name.starts_with(trait_names::has_prefix)) {
            return function.is_provided ? "{ return true; }"
                : "{ return " + external_name(function) + "() || " + member_name(function) + "(); }";
        }
        auto names = std::vector<std::string>{};
        auto types = std::vector<std::string>{};
        for (const auto& value : function.template_parameters) {
            if (value.archetype.empty()) return "{ return " + std::string{name == external_name(function) ? "false" : "true"} + "; }";
            names.push_back(value.name);
            types.push_back(value.archetype);
        }
        const auto checked = with_types(function, [&](const std::string& text) { return with_names_replaced(text, names, types); });
        auto parameters = std::string{};
        for (auto index = std::size_t{0}; index < checked.parameters.size(); ++index) {
            const auto& [passing, type] = checked.parameters[index];
            parameters += (index == 0 ? "" : ", ") + cpp1_parameter(type, passing, index);
        }
        parameters = after_object(function, std::string{implementer} + (function.is_inout ? "& " : " const& ") + trait_names::object, parameters);
        auto arguments = std::string{};
        for (const auto& value : types) arguments += (arguments.empty() ? "" : ", ") + cpp1_type(value, grammar_);
        const auto is_external = name == external_name(function);
        const auto called = (is_external ? cpp1_implementation() + "::" : function.is_static ? "__cpp2_T::" : "__cpp2_self.") +
            "template " + cpp1_identifier(function.name) + "<" + arguments + ">(" +
            (is_external ? after_object(function, trait_names::object, cpp1_arguments(function)) : cpp1_arguments(function)) + ")";
        return "{ return requires" + (parameters.empty() ? "" : "(" + parameters + ")") + " { " +
            (function.return_type.empty() ? called + ";" : "{ " + called + " } -> std::convertible_to<" +
                cpp1_type(argument_text(checked.return_type), grammar_) + ">;") + " }; }";
    }

    // The Cpp1 body of `__cpp2_member_i` for an operator: whether the operator
    // applies to a `T`, by a member, another operator function or the language.
    [[nodiscard]] auto operator_condition(const trait_function& function) const -> std::string {
        auto parameters = std::string{implementer} + (function.is_inout ? "& " : " const& ") +
            std::string{trait_names::object};
        for (auto index = std::size_t{0}; index < function.parameters.size(); ++index) {
            const auto& [passing, type] = function.parameters[index];
            parameters += ", " + cpp1_parameter(type, passing, index);
        }
        const auto applied = operator_expression(function, cpp1_arguments(function));
        const auto result = function.returns_forward ? forwarded_type(function) : argument_text(function.return_type);
        return "{ return requires(" + parameters + ") { " + (function.return_type.empty() ? applied + ";"
            : function.returns_forward ? "{ &(" + applied + ") } -> std::convertible_to<std::add_pointer_t<" +
                                             cpp1_type(result, grammar_) + ">>;"
            : "{ " + applied + " } -> std::convertible_to<" + cpp1_type(result, grammar_) + ">;") + " }; }";
    }

    // The Cpp1 body of `__cpp2_default_i`, which calls the function of that name
    // of `Trait_defaults`, an lvalue as its `inout this` functions require.
    [[nodiscard]] auto default_body(const trait_function& function) const -> std::string {
        const auto defaults = cpp1_instance({trait_names::defaults(name_), arguments_}, grammar_,
            std::string{implementer} + (function.is_inout || function.is_static ? "" : " const"));
        const auto call = cpp1_member(function, default_name(function)) + "(" + cpp1_arguments(function) + "); }";
        return function.is_static ? "{ return " + defaults + "::" + call
            : "{ auto __cpp2_defaults = " + defaults + "{__cpp2_self}; return __cpp2_defaults." + call;
    }

    // `Trait_archetype`: a type with exactly the trait's functions, which may be
    // instantiated against but never called. A function the trait provides calls
    // its body, which is so checked against the trait's functions. An associated
    // type is a type without members, or the archetype of the trait that bounds it.
    // No body is checked where a concept bounds one, which that type does not satisfy.
    [[nodiscard]] auto archetype_type() const -> std::string {
        auto result = trait_names::archetype(name_) + ": @cpp1_rule_of_zero" + parameters() + " type = {\n";
        for (const auto& value : trait_.associated) {
            result += "    " + value.name + (value.is_self() ? ": type == " + archetype() + ";\n"
                : value.is_bounded_by_trait
                ? ": type == " + template_instance(trait_names::archetype(value.bound.name), {}, value.bound.arguments) + ";\n"
                : ": @cpp1_rule_of_zero type = { }\n");
        }
        const auto checked = has_archetypes(trait_);
        for (const auto& function : trait_.functions) {
            if (function.is_constant) continue;
            const auto calls = checked && function.is_provided;
            result += "    " + function.name + ": " + template_prefix(function) + signature(function, "", calls) +
                (calls ? body(function, call_of(function, archetype(), default_name(function) + template_arguments(function), "this"))
                       : " = { std::abort(); }\n");
        }
        return result + "}\n";
    }

    // The Cpp1 checks of the bodies that a generic trait provides, which name
    // each in an instance of `Trait_archetype`: with `Trait_T` for a template
    // parameter `T`, or the archetype of the trait that bounds it. Empty with a
    // value parameter or another concept.
    [[nodiscard]] auto body_checks() const -> std::string {
        if (!is_generic() || !has_archetypes(trait_)) return {};
        auto names = std::vector<std::string>{};
        auto archetypes = std::vector<std::string>{};
        for (const auto& value : trait_.parameters) {
            if (!is_opaque(value) && !value.is_bounded_by_trait) return {};
            archetypes.push_back(is_opaque(value) ? trait_names::member(name_, value.name)
                : template_instance(trait_names::archetype(value.bound.name), {},
                                    with_names_replaced(value.bound.arguments, names, archetypes)));
            names.push_back(value.name);
        }
        const auto instance = trait_instance{trait_names::archetype(name_), archetypes};
        auto result = std::string{};
        for (const auto& function : trait_.functions) {
            if (!function.is_provided || function.is_generic() ||
                std::ranges::count(trait_.functions, function.name, &trait_function::name) != 1) {
                continue;
            }
            result += (result.empty() ? "" : "\n") + std::string{"static_assert((static_cast<void>(&"} +
                cpp1_instance(instance, grammar_) + "::" + cpp1_identifier(function.name) + "), true), \"the body of " +
                function.name + " is checked against " + template_instance(instance.name, {}, instance.arguments) +
                "\");";
        }
        return result;
    }

    // `dyn_Trait`: a value holding any copyable type satisfying the trait, through
    // the inner `@interface` `__cpp2_interface` and its implementation
    // `__cpp2_model<__cpp2_T>`, which holds the value. It is a template for the
    // trait's associated types.
    [[nodiscard]] auto dyn() const -> std::string {
        const auto [parameters, aliases] = associated_parameters();
        const auto dyn = trait_names::dyn(name_);
        const auto held = "<__cpp2_T: " + template_instance(name_, {}, arguments_) + "> ";
        auto same_types = std::string{};
        for (const auto& value : trait_.associated) {
            same_types += " && std::same_as<" +
                with_associated_types(value.name, trait_.associated, implementer) + ", " + value.name + ">";
        }
        auto interface = std::string{};
        auto model = std::string{};
        auto forwarders = std::string{};
        for (const auto& function : trait_.functions) {
            interface += "        " + function.name + ": " + signature(function, "", true) + ";\n";
            model += "        " + function.name + ": " + signature(function, "override ", true) +
                body(function, call_of(function, implementer, calls_name(function), "__cpp2_value"));
            // `unique_ptr` does not propagate `const`, so a `this` function calls
            // through a const reference to reach the interface's `this` overload.
            const auto target = function.is_inout ? "__cpp2_self*" : "std::as_const(__cpp2_self*)";
            forwarders += "    " + function.name + ": " + signature(function, "", true) +
                body(function, std::string{target} + ".." + function.name + "(" +
                                   argument_list(function) + ")");
        }
        return dyn + ":" + parameters + " type = {\n" + aliases +
            "    __cpp2_interface: @interface type = {\n"
            "        __cpp2_clone: (this) -> std::unique_ptr<__cpp2_interface>;\n" + interface +
            "    }\n"
            "    __cpp2_model: " + held + "type = {\n"
            "        this: __cpp2_interface = ();\n"
            "        __cpp2_value: __cpp2_T;\n"
            "        operator=: (out this, copy value: __cpp2_T) = { __cpp2_value = move value; }\n"
            "        __cpp2_clone: (override this) -> std::unique_ptr<__cpp2_interface> = "
            "std::make_unique<__cpp2_model>(__cpp2_value);\n" + model +
            "    }\n"
            "    __cpp2_self: std::unique_ptr<__cpp2_interface>;\n"
            "    operator=: " + held + "(implicit out this, copy value: __cpp2_T) "
            "requires !std::same_as<__cpp2_T, " + dyn + "> && std::copy_constructible<__cpp2_T>" +
            same_types + " = { __cpp2_self = std::make_unique<__cpp2_model<__cpp2_T>>(move value); }\n"
            "    operator=: (out this, that) = { __cpp2_self = that.__cpp2_self*.__cpp2_clone(); }\n"
            "    operator=: (out this, move that) = { __cpp2_self = move that.__cpp2_self; }\n"
            "    operator=: (inout this, that) = { __cpp2_self = that.__cpp2_self*.__cpp2_clone(); }\n"
            "    operator=: (inout this, move that) = { __cpp2_self = move that.__cpp2_self; }\n" +
            forwarders + "}\n";
    }

private:
    // `aliased`, the function `function` with its types named by their aliases,
    // with those that are a template parameter of the trait named by it, so that
    // a call deduces each; nothing where that does not tell every parameter.
    [[nodiscard]] auto with_deduced_types(const trait_function& function, trait_function aliased) const
        -> std::optional<trait_function> {
        for (const auto& value : trait_.parameters) {
            auto found = false;
            for (auto index = std::size_t{0}; index < function.parameters.size(); ++index) {
                if (!value.type.empty() || function.parameters[index].type.text != value.name) continue;
                aliased.parameters[index].type = parse_type(value.name);
                found = true;
            }
            if (!found) return std::nullopt;
        }
        return aliased;
    }

    // `const T == value;`, the constant `function` of the type `type`.
    [[nodiscard]] static auto constant(const trait_function& function, const std::string& type) -> std::string {
        return "const " + cpp2_text(function.return_type) + " == " + call_of(function, type, calls_name(function), {}) + ";\n";
    }

    // `implementation` in the Cpp1 body of a function of `Trait_calls`.
    [[nodiscard]] auto cpp1_implementation() const -> std::string {
        const auto result = implementation(
            "std::declval<" + cpp1_instance({trait_names::archetype(name_), arguments_}, grammar_) + " const*>()",
            "std::declval<std::remove_cvref_t<__cpp2_T> const*>()");
        return is_generic() ? cpp1_type(result, grammar_) : result;
    }

    // The name in `Trait_calls` of the argument for the parameter `value` of a generic trait.
    [[nodiscard]] static auto argument_alias(const trait_parameter& value) -> std::string {
        return std::string{generated_name_prefix} + "argument_" + value.name;
    }

    // Whether a function has a template parameter without a bound.
    [[nodiscard]] auto has_opaque() const -> bool {
        return std::ranges::any_of(functions_, [](const trait_function& function) {
            return std::ranges::any_of(function.template_parameters, [](const auto& value) { return value.type.empty(); });
        });
    }

    static constexpr auto type_pointer = "std::remove_cvref_t<__cpp2_T> const*";

    [[nodiscard]] auto is_generic() const -> bool { return !trait_.parameters.empty(); }

    // `Trait_calls<__cpp2_T, T>` for the name `Trait_calls`.
    [[nodiscard]] auto instance(const std::string& name, const std::string& type) const -> std::string {
        return template_instance(name, type, arguments_);
    }

    [[nodiscard]] auto archetype() const -> std::string { return instance(trait_names::archetype(name_), {}); }

    // `<first, T>`, or ` <T>` without `first`, which is empty for no parameters.
    [[nodiscard]] auto parameters(const std::string& first = {}) const -> std::string {
        if (first.empty()) return parameters_.empty() ? "" : " <" + parameters_ + ">";
        return template_instance({}, first, parameters_);
    }

    // The template parameters of the trait, then `__cpp2_Item` for each
    // associated type, and the declarations of the names of those.
    [[nodiscard]] auto associated_parameters() const -> std::pair<std::string, std::string> {
        auto result = std::pair{parameters_, std::string{}};
        for (const auto& value : trait_.associated) {
            const auto name = std::string{generated_name_prefix} + value.name;
            result.first += (result.first.empty() ? "" : ", ") + name;
            result.second += "    " + value.name + ": type == " + name + ";\n";
        }
        if (!result.first.empty()) result.first = " <" + result.first + ">";
        return result;
    }

    // Whether the associated type `value` satisfies its bound.
    [[nodiscard]] static auto bound_of(const associated_type& value) -> std::string {
        return template_instance(value.is_bounded_by_trait ? trait_names::implemented(value.bound.name) : value.bound.name,
                                 value.name, value.bound.arguments);
    }

    // Whether the bodies are checked with a type without members, `Trait_T`,
    // for the template parameter `value`.
    [[nodiscard]] static auto is_opaque(const trait_parameter& value) -> bool {
        return value.type.empty() && value.bound.name.empty();
    }

    // The implementation that an `@impl<Trait, T>` declares, as the type of the
    // result of `__cpp2_implements`, in terms of pointers to the trait's archetype
    // and to `T`. For a type that implements the trait by its own members, that type.
    [[nodiscard]] auto implementation(const std::string& trait, const std::string& type) const
        -> std::string {
        const auto result = "decltype(__cpp2_implements(" + trait + ", " + type + ", 0))::type";
        return is_generic() ? "std::tuple_element_t<0, type " + result + ">" : result;
    }

    const trait_info& trait_;
    expression_grammar grammar_;
    std::string name_;
    // `T: type, N: i32` as declared, without bounds, and `T` and `N`.
    std::string parameters_;
    std::vector<std::string> arguments_;
    // Its own functions and associated types.
    std::vector<trait_function> functions_;
    std::vector<associated_type> associated_;
};

// The result of the `__cpp2_implements` that says that the functions of the
// type `functions` implement `trait` for `type`; a generic trait's also leads
// to its `Trait_calls`.
auto implementation_type(const trait_instance& trait, const std::string& functions,
                         const std::string& calls) -> std::string {
    return "std::type_identity<" + (trait.arguments.empty()
        ? functions : "std::tuple<" + functions + ", " + calls + ">") + ">";
}

// The type of the parameter that tells the implementation declared by `type` apart.
auto implementation_tag(const std::string& type) -> std::string {
    return "cpp2::impl::implementation<\"" + type + "\">";
}

// Adds to `type` the public member `name`, the Cpp1 `text`.
auto add_cpp1_member(ir_program& program, ir_declaration& type, const std::string& name,
                     std::string text) -> void {
    auto member = ir_declaration{};
    member.kind = declaration_kind::function;
    member.name = std::string{generated_name_prefix} + name;
    member.scope = declaration_scope::type_scope;
    member.access = access_kind::public_access;
    member.span = type.span;
    member.is_generated = true;
    member.is_type_member = true;
    member.cpp1_text = std::move(text);
    member.symbol = add_symbol(program, {invalid_symbol, member.name, member.kind, type.symbol, 0,
                                         member.type, member.span, true});
    type.members.push_back(std::move(member));
}

// Adds to `type` the declaration `__cpp2_implements`, found by argument-dependent
// lookup from the archetype of each of `traits` and `type`, which says that
// `type`, and so a type derived from it, implements them. Those that a program
// declares are templates with a parameter `implementation<"X">` of their own, so
// that none is a better match than another: two for the same type are ambiguous.
// Those of a type `generated` for a trait are better than any.
auto add_implementations(ir_program& program, ir_declaration& type,
                         const std::vector<trait_instance>& traits, bool generated) -> void {
    const auto name = cpp1_identifier(type.name);
    const auto tag = generated ? "int" : implementation_tag(qualified_name(program, type.symbol));
    auto text = std::string{};
    for (const auto& trait : traits) {
        const auto add = [&](const std::string& argument) {
            text += std::string{text.empty() ? "" : " "} + (generated ? "" : "template<typename...> ") +
                "[[maybe_unused]] friend auto " + std::string{generated_name_prefix} + "implements(" + argument +
                ", " + name + " const*, " + tag + ") -> " +
                implementation_type(trait, name, cpp1_instance({trait_names::calls(trait.name), trait.arguments}, program.grammar, name)) +
                " { return {}; }";
        };
        add(cpp1_instance({trait_names::archetype(trait.name), trait.arguments}, program.grammar) + " const*");
        if (!trait.arguments.empty()) add(cpp1_instance({trait_names::any(trait.name), {}}, program.grammar) + " const*");
    }
    add_cpp1_member(program, type, "implements", std::move(text));
}

// Parses Cpp2 declarations generated for the trait `origin`, declared in
// `parent` (null at file scope).
auto parse_declarations(std::string_view text, const ir_declaration* parent,
                        const ir_declaration& origin, ir_program& program,
                        const experiment_set& experiments,
                        std::vector<diagnostic>& diagnostics) -> std::vector<ir_declaration> {
    auto file_scope = ir_declaration{};
    file_scope.kind = declaration_kind::namespace_node;
    auto parsed = parse_generated_members(text, parent == nullptr ? file_scope : *parent,
                                          program, origin.span, experiments);
    if (!parsed.error.empty()) {
        add_error(diagnostics, origin.span, trait_generated_code_code,
                  internal_error_message("'@trait' generated code that is not valid Cpp2 (" +
                                         parsed.error + ")") + ":\n" + std::string{text});
        return {};
    }
    if (parent == nullptr) {
        for (auto& declaration : parsed.members) declaration.scope = declaration_scope::file;
    }
    return std::move(parsed.members);
}

}

auto trait_table::named_by(const ir_declaration& type, std::size_t index) const
    -> const trait_info* {
    const auto found = named.find({type.symbol, index});
    return found == named.end() ? nullptr : &found->second;
}

auto trait_info::arguments() const -> std::vector<std::string> {
    auto names = std::vector<std::string>{};
    for (const auto& value : parameters) names.push_back(value.name);
    return names;
}

auto trait_info::described() const -> std::string {
    return template_instance(name, {}, arguments());
}

auto trait_info::not_dyn() const -> std::string {
    const auto function = std::ranges::find_if(functions, &trait_function::is_static);
    if (function != functions.end()) {
        return function->is_constant ? "it has the constant '" + function->name + "'"
                                     : "its function '" + function->name + "' takes no 'this'";
    }
    const auto generic = std::ranges::find_if(functions, &trait_function::is_generic);
    if (generic != functions.end()) return "its function '" + generic->name + "' is generic";
    return std::ranges::any_of(associated, &associated_type::is_self)
        ? "it names 'Self' outside the bodies of its functions" : "";
}

auto collect_traits(const ir_program& program) -> trait_table {
    auto result = trait_table{};
    auto needs_scopes = false;
    const auto add = [&](const ir_declaration& declaration) -> trait_info& {
        auto& info = result.traits[declaration.symbol];
        info.symbol = declaration.symbol;
        info.name = declaration.name;
        info.qualified_name = qualified_name(program, declaration.symbol);
        return info;
    };
    auto declared = std::vector<const ir_declaration*>{};
    ir_detail::visit_declarations(program.declarations, [&](const ir_declaration& declaration) {
        if (declaration.kind != declaration_kind::type) return;
        needs_scopes = needs_scopes || has_metafunction(declaration, metafunction_name::impl);
        if (!has_metafunction(declaration, metafunction_name::trait)) return;
        auto& info = add(declaration);
        for (const auto& value : declaration.template_parameters) {
            info.parameters.push_back({value.name, value.type.text, {}, false, default_argument(value)});
        }
        // `apply_trait` reports the errors.
        auto errors = std::vector<diagnostic>{};
        if (auto functions = declared_functions(declaration, {info.qualified_name, info.arguments()}, errors)) {
            info.functions = std::move(*functions);
        }
        needs_scopes = needs_scopes || !info.parameters.empty() ||
            std::ranges::any_of(declaration.members, [](const auto& member) {
            return is_required_trait(member) || is_associated_type(member) || !member.template_parameters.empty();
        });
        declared.push_back(&declaration);
    });
    // An included header's traits have become concepts.
    ir_detail::visit_declarations(program.included, [&](const ir_declaration& declaration) {
        if (declaration.kind == declaration_kind::concept_declaration &&
            has_metafunction(declaration, metafunction_name::trait)) {
            auto& info = add(declaration);
            for (const auto& value : declaration.template_parameters) {
                if (&value != &declaration.template_parameters.front()) {
                    // The concept names the implementing type, its first parameter.
                    info.parameters.push_back({value.name, value.type.text, {}, false, with_names_replaced(
                        default_argument(value), {declaration.template_parameters.front().name},
                        {std::string{associated_type::self_name}})});
                }
            }
            info.functions = declaration.trait.functions;
            info.associated = declaration.trait.associated;
            info.required = declaration.trait.required;
        }
    });
    if (!needs_scopes) return result;
    const auto scopes = scope_model{program};
    const auto lookup = [&](std::string_view name, scope_point point) {
        const auto* entry = scopes.lookup(name, point);
        return entry == nullptr ? nullptr : scopes.resolve(*entry);
    };
    // The trait or concept that `type` names as a bound. A concept without an
    // entry is that of Cpp1 code.
    const auto bound_at = [&](const type_id& type, scope_point point)
        -> std::pair<const scope_model::entry*, trait_info*> {
        const auto* entry = lookup(name_without_arguments(type), point);
        const auto found = entry == nullptr ? result.traits.end() : result.traits.find(entry->symbol);
        return {entry, found == result.traits.end() ? nullptr : &found->second};
    };
    const auto is_concept = [](const scope_model::entry* entry) {
        return entry != nullptr && entry->kind == scope_model::entry_kind::concept_declaration;
    };
    // Each trait after those it requires, whose functions it has.
    auto complete = std::set<symbol_id>{};
    const auto complete_trait = [&](const auto& self, const ir_declaration& declaration,
                                    std::vector<symbol_id> requiring) -> void {
        if (!complete.insert(declaration.symbol).second) return;
        requiring.push_back(declaration.symbol);
        auto& info = result.traits[declaration.symbol];
        const auto outside = scopes.outside(declaration.symbol);
        for (auto index = std::size_t{0}; index < info.parameters.size(); ++index) {
            const auto& type = declaration.template_parameters[index].type;
            const auto [entry, trait] = bound_at(type, outside);
            if (trait == nullptr && !is_concept(entry) &&
                !names_std_concept(name_without_arguments(type))) {
                continue;
            }
            info.parameters[index].bound = {trait == nullptr ? name_without_arguments(type) : trait->qualified_name,
                trait == nullptr ? arguments_of(type) : with_defaults(arguments_of(type), *trait, info.parameters[index].name)};
            info.parameters[index].is_bounded_by_trait = trait != nullptr;
            info.parameters[index].type.clear();
        }
        auto functions = std::vector<trait_function>{};
        const auto required_arguments = [&](const ir_declaration& member) {
            const auto* found = bound_at(member.type, outside).second;
            return found == nullptr ? arguments_of(member.type)
                : with_defaults(arguments_of(member.type), *found, std::string{associated_type::self_name});
        };
        if (declares_with_self(declaration) ||
            std::ranges::any_of(declaration.members, [&](const ir_declaration& member) {
                return is_required_trait(member) && std::ranges::any_of(required_arguments(member), [](const auto& value) {
                    return detail::names_word(value, associated_type::self_name);
                });
            })) {
            info.associated.push_back({std::string{associated_type::self_name}, {}, {}});
        }
        for (const auto& member : declaration.members) {
            if (!is_required_trait(member)) continue;
            const auto [entry, found] = bound_at(member.type, outside);
            const auto arguments = required_arguments(member);
            if (found == nullptr ||
                std::ranges::find(requiring, entry->symbol) != requiring.end()) {
                info.invalid_requirements[member.symbol] = "'" + member.type.text +
                    "' is not a trait that '" + info.name + "' can require";
                continue;
            }
            if (auto message = argument_error(*found, arguments.size()); !message.empty()) {
                info.invalid_requirements[member.symbol] = std::move(message);
                continue;
            }
            for (const auto* other : declared) {
                if (other->symbol == entry->symbol) self(self, *other, requiring);
            }
            const auto required = instantiated(*found, arguments);
            auto traits = required.required;
            traits.push_back({required.qualified_name, required.arguments()});
            for (const auto& value : required.associated) {
                if (std::ranges::none_of(info.associated, [&](const associated_type& other) {
                        return other.name == value.name && other.trait == value.trait;
                    })) {
                    info.associated.push_back(value);
                }
            }
            for (const auto& trait : traits) {
                if (std::ranges::find(info.required, trait) != info.required.end()) continue;
                info.required.push_back(trait);
                for (const auto& function : required.functions) {
                    if (!(function.trait == trait)) continue;
                    functions.push_back(function.is_generic() ? with_types(function, [&](const std::string& text) {
                        return with_names_replaced(text, found->arguments(), arguments);
                    }) : with_type_aliases(function, declared_name));
                }
            }
        }
        for (const auto& member : declaration.members) {
            if (!is_associated_type(member)) continue;
            auto value = associated_type{member.name, {info.qualified_name, info.arguments()}, {}};
            if (member.kind == declaration_kind::type) {
                value.has_default = !member.alias.empty();
                for (const auto& other : declaration.members) {
                    if (!value.has_default || !is_associated_type(other) ||
                        !detail::names_word(member.alias.source(), other.name)) {
                        continue;
                    }
                    info.invalid_requirements[member.symbol] = "the default of the associated type '" + member.name +
                        "' cannot name the associated type '" + other.name + "'";
                }
            }
            else {
                const auto [entry, bound] = bound_at(member.type, outside);
                const auto arguments = bound == nullptr ? arguments_of(member.type)
                    : with_defaults(arguments_of(member.type), *bound, member.name);
                if (bound != nullptr) {
                    value.bound = {bound->qualified_name, arguments};
                    value.is_bounded_by_trait = true;
                    if (auto message = argument_error(*bound, arguments.size()); !message.empty()) {
                        info.invalid_requirements[member.symbol] = std::move(message);
                    }
                }
                else if (entry == nullptr || is_concept(entry)) {
                    value.bound = {name_without_arguments(member.type), arguments};
                }
                else {
                    info.invalid_requirements[member.symbol] = "'" + member.type.text +
                        "' is not a trait or concept that can bound the associated type '" +
                        member.name + "'";
                }
            }
            info.associated.push_back(std::move(value));
        }
        for (auto& function : info.functions) {
            function.associated = info.associated;
            if (!function.is_generic()) continue;
            for (auto& value : function.template_parameters) {
                if (value.type.empty()) value.archetype = trait_names::opaque(info.qualified_name);
                const auto type = parse_type(value.type, {}, program.grammar);
                const auto* bound = value.type.empty() ? nullptr : bound_at(type, outside).second;
                if (bound != nullptr && bound->symbol != info.symbol && has_archetypes(*bound) && arguments_of(type).empty()) {
                    value.archetype = trait_names::archetype(bound->qualified_name);
                }
            }
            auto local = info.arguments();
            for (const auto& value : info.associated) local.push_back(value.name);
            for (const auto& value : function.template_parameters) local.push_back(value.name);
            function = with_types(std::move(function), [&](const std::string& text) {
                auto names = std::vector<std::string>{};
                auto qualified = std::vector<std::string>{};
                const auto add = [&](const auto& self, const type_id& type) -> void {
                    if (type.kind == type_kind::name && !type.is_global && !type.components.empty()) {
                        const auto& name = type.components.front().identifier;
                        const auto* entry = std::ranges::find(local, name) == local.end() ? scopes.lookup(name, outside) : nullptr;
                        if (entry != nullptr) {
                            names.push_back(name);
                            qualified.push_back(scopes.qualified_name(*entry));
                        }
                    }
                    for (const auto& component : type.components) {
                        for (const auto& argument : component.arguments) self(self, argument);
                    }
                    for (const auto& child : type.children) self(self, child);
                };
                add(add, parse_type(text, {}, program.grammar));
                return with_names_replaced(text, names, qualified);
            });
        }
        std::ranges::move(info.functions, std::back_inserter(functions));
        info.functions = std::move(functions);
    };
    for (const auto* declaration : declared) complete_trait(complete_trait, *declaration, {});
    // The archetypes of the traits that bound the template parameters of
    // `declaration`; empty if another has none.
    const auto archetypes = [&](const ir_declaration& declaration) {
        auto names = std::vector<std::string>{};
        auto values = std::vector<std::string>{};
        for (const auto& parameter : declaration.template_parameters) {
            const auto* trait = bound_at(parameter.type, scopes.inside(declaration.symbol)).second;
            if (trait == nullptr || parameter.is_variadic || !has_archetypes(*trait) ||
                !declaration.requires_clause.empty()) {
                return std::vector<std::string>{};
            }
            const auto arguments = with_defaults(arguments_of(parameter.type), *trait, parameter.name);
            // An archetype cannot be an argument of itself.
            if (std::ranges::any_of(arguments, [&](const auto& value) { return detail::names_word(value, parameter.name); })) {
                return std::vector<std::string>{};
            }
            values.push_back(template_instance(trait_names::archetype(trait->qualified_name), {},
                with_names_replaced(arguments, names, values)));
            names.push_back(parameter.name);
        }
        return values;
    };
    // The traits implemented for each type, by the symbol or text of the type
    // and of the trait's arguments.
    auto implemented = std::set<std::pair<symbol_id, std::vector<std::string>>>{};
    ir_detail::visit_declarations(program.declarations, [&](const ir_declaration& declaration) {
        if (declaration.kind != declaration_kind::type) return;
        for (auto index = std::size_t{0}; index < declaration.metafunctions.size(); ++index) {
            const auto& [name, span, arguments] = declaration.metafunctions[index];
            if (name != metafunction_name::impl || arguments.empty()) continue;
            const auto key = std::pair{declaration.symbol, index};
            const auto outside = scopes.outside(declaration.symbol);
            const auto named = parse_type(unescaped_names(arguments.front().text), {}, program.grammar);
            const auto [entry, trait] = bound_at(named, outside);
            if (entry == nullptr) result.undeclared.insert(key);
            if (trait == nullptr) continue;
            auto parameters = std::vector<std::string>{};
            for (const auto& value : declaration.template_parameters) {
                parameters.push_back(value.name + (value.is_variadic ? "..." : ""));
            }
            const auto trait_arguments = with_defaults(arguments_of(named), *trait, arguments.size() > 1
                ? unescaped_names(arguments[1].text) : template_instance(declaration.name, {}, parameters));
            if (auto message = argument_error(*trait, trait_arguments.size()); !message.empty()) {
                result.misapplied[key] = std::move(message);
                continue;
            }
            result.named[key] = instantiated(*trait, trait_arguments);
            // Whether two templates are for the same types shows at their use.
            if (arguments.size() > 1 && !declaration.template_parameters.empty()) {
                result.archetypes[declaration.symbol] = archetypes(declaration);
                const auto space = std::string{detail::qualifier_name(qualified_name(program, declaration.symbol))};
                // Whether `type` names no type of `space`. One that this
                // translation unit does not declare may be of any, unless `std::` says.
                const auto is_foreign = [&](const auto& self, const std::string& text, int depth = 0) -> bool {
                    const auto type = parse_type(text, {}, program.grammar);
                    if (type.kind == type_kind::fundamental) return true;
                    if (type.kind != type_kind::name || depth > max_alias_depth) return false;
                    const auto name = name_without_arguments(type);
                    if (std::ranges::find(declaration.template_parameters, name, &template_parameter::name) !=
                        declaration.template_parameters.end()) {
                        return true;
                    }
                    if (const auto* found = scopes.lookup(name, outside); found != nullptr) {
                        if (!found->alias.empty()) return !found->is_template && self(self, found->alias, depth + 1);
                        found = scopes.resolve(*found);
                        const auto of = std::string{detail::qualifier_name(scopes.qualified_name(*found))};
                        if (!found->bases.empty() || of == space || (!space.empty() && of.starts_with(space + "::"))) return false;
                    }
                    else if (!name.starts_with(std_qualifier) && !name.starts_with("::std::")) return false;
                    return std::ranges::all_of(arguments_of(type), [&](const std::string& argument) {
                        return self(self, argument, depth + 1);
                    });
                };
                if (space != detail::qualifier_name(trait->qualified_name) &&
                    is_foreign(is_foreign, unescaped_names(arguments[1].text)) &&
                    std::ranges::all_of(trait_arguments, [&](const std::string& argument) {
                        return is_foreign(is_foreign, argument);
                    })) {
                    result.foreign.insert(declaration.symbol);
                }
                continue;
            }
            const auto identity = [&](const auto& self, const std::string& type, int depth = 0) -> std::string {
                const auto* found = lookup(type, outside);
                if (found == nullptr) return cpp1_type(type, program.grammar);
                // An alias, `A: type == Vec<int>`, is what it names, unless it
                // names itself.
                const auto* named = scopes.lookup(type, outside);
                if (!named->alias.empty() && !named->is_template && depth < max_alias_depth) {
                    return self(self, named->alias, depth + 1);
                }
                auto values = arguments_of(parse_type(type, {}, program.grammar));
                for (auto& value : values) value = self(self, value);
                return template_instance(std::to_string(found->symbol), {}, values);
            };
            auto types = std::vector{arguments.size() > 1 ? identity(identity, unescaped_names(arguments[1].text))
                                                          : std::to_string(declaration.symbol)};
            for (const auto& argument : trait_arguments) types.push_back(identity(identity, argument));
            if (!implemented.emplace(entry->symbol, std::move(types)).second) result.repeated.insert(key);
        }
    });
    return result;
}

auto apply_trait(ir_program& program, ir_declaration& type, const ir_declaration* parent,
                 const trait_table& traits, const experiment_set& experiments,
                 std::vector<diagnostic>& diagnostics) -> surrounding_declarations {
    if (parent != nullptr && parent->kind != declaration_kind::namespace_node) {
        add_error(diagnostics, type.span, "trait-scope",
                  "a trait can only be declared at namespace scope");
        return {};
    }
    const auto& info = traits.traits.at(type.symbol);
    if (!declared_functions(type, {info.qualified_name, info.arguments()}, diagnostics)) return {};
    auto failed = false;
    for (const auto& member : type.members) {
        const auto found = info.invalid_requirements.find(member.symbol);
        if (found == info.invalid_requirements.end()) continue;
        add_error(diagnostics, member.span, "trait-requirement", found->second);
        failed = true;
    }
    const auto described = [](const trait_instance& trait) {
        return template_instance(trait.name.substr(2), {}, trait.arguments);
    };
    const auto& functions = info.functions;
    for (auto function = functions.begin(); function != functions.end(); ++function) {
        const auto other = std::find_if(functions.begin(), function, [&](const auto& value) {
            return is_named_by(value, function->name, function->parameters.size()) && !(value.trait == function->trait);
        });
        if (other == function) continue;
        add_error(diagnostics, type.span, trait_function_conflict_code,
                  "the trait '" + type.name + "' has a function '" + function->name + "' from '" +
                  described(other->trait) + "' and another from '" + described(function->trait) + "'");
        failed = true;
    }
    const auto& associated = info.associated;
    for (auto value = associated.begin(); value != associated.end(); ++value) {
        const auto other = std::find_if(associated.begin(), value,
            [&](const associated_type& earlier) { return earlier.name == value->name; });
        if (other == value) continue;
        add_error(diagnostics, type.span, "trait-type-conflict",
                  "the trait '" + type.name + "' has an associated type '" + value->name + "' from '" +
                  described(other->trait) + "' and another from '" + described(value->trait) + "'");
        failed = true;
    }
    // The declarations of the trait's scope, also in another block of a
    // reopened namespace.
    const auto scope = scope_name(program, type.symbol);
    const auto generator = trait_generator{info, program.grammar};
    const auto names = generator.names();
    for (const auto& value : own_of(associated, info.qualified_name)) {
        const auto name = trait_names::member(type.name, value.name);
        if (std::ranges::count(names, name) == 1) continue;
        add_error(diagnostics, type.span, trait_generated_name_code, "the trait '" + type.name +
                  "' declares '" + name + "'; rename its associated type '" + value.name + "'");
        failed = true;
    }
    ir_detail::visit_declarations(program.declarations, [&](const ir_declaration& declaration) {
        const auto name = std::ranges::find(names, declaration.name);
        if (name == names.end() || declaration.is_generated ||
            scope_name(program, declaration.symbol) != scope) {
            return;
        }
        add_error(diagnostics, declaration.span, trait_generated_name_code,
                  "the trait '" + type.name + "' declares '" + *name + "'; rename this declaration");
        failed = true;
    });
    if (failed) return {};
    const auto& own = generator.functions();
    const auto has_defaults = std::ranges::any_of(own, &trait_function::is_provided);
    auto default_types = std::string{};
    for (const auto& member : type.members) {
        if (member.kind == declaration_kind::type && !member.alias.empty()) {
            default_types += generator.default_type(member.name, member.alias.source());
        }
    }
    auto before = parse_declarations(
        default_types + generator.implementations() + generator.types() + generator.calls() +
            (has_defaults ? generator.defaults() : std::string{}),
        parent, type, program, experiments, diagnostics);
    auto concept_declaration = parse_declarations(generator.concept_declaration(), parent, type,
                                                  program, experiments, diagnostics);
    auto after = parse_declarations(
        generator.archetype_type() + (info.not_dyn().empty() ? generator.dyn() : std::string{}) +
            generator.function_templates() + generator.operator_templates(),
        parent, type, program, experiments, diagnostics);
    const auto calls = std::ranges::find(before, trait_names::calls(type.name), &ir_declaration::name);
    if (calls == before.end() || concept_declaration.size() != 1 || after.empty()) return {};
    after.front().trailing_cpp1 = generator.body_checks();
    auto implemented = info.required;
    implemented.push_back({info.qualified_name, info.arguments()});
    for (auto& declaration : after) {
        if (declaration.kind == declaration_kind::type) {
            add_implementations(program, declaration, implemented, true);
        }
    }
    for (const auto& function : own) {
        for (auto& member : calls->members) {
            if (member.name == calls_name(function)) member.cpp1_body = generator.call_body(function);
            else if (function.is_found_by_trait() &&
                     (member.name == member_name(function) || member.name == external_name(function) ||
                      member.name == trait_names::has(function.index))) {
                member.cpp1_body = function.is_constant ? generator.constant_condition(function, member.name)
                                                        : generator.generic_condition(function, member.name);
            }
            else if (member.name == default_name(function)) member.cpp1_body = generator.default_body(function);
            else if (member.name == member_name(function) && is_operator_name(function.name)) {
                member.cpp1_body = generator.operator_condition(function);
            }
            else continue;
            member.function_statements.reset();
        }
    }
    // The provided bodies become members of `Trait_defaults`, which has the
    // trait's span, since a scope is found by a position in it, but begins
    // later than the concept, so that it is the innermost.
    if (has_defaults) {
        auto span = type.span;
        ++span.begin.column;
        before.back().span = span;
        before.back().is_generated = false;
        program.symbols[before.back().symbol - 1].span = span;
    }
    auto index = std::size_t{0};
    for (auto& member : type.members) {
        if (is_associated_type(member)) program.symbols[member.symbol - 1].name.clear();
        if (member.is_generated || (member.kind != declaration_kind::function && !is_associated_constant(member))) continue;
        const auto& function = own[index++];
        if (!function.is_provided) continue;
        auto& defaults = before.back();
        member.name = default_name(function);
        if (!function.is_static) member.this_object = "__cpp2_object";
        program.symbols[member.symbol - 1].name = member.name;
        program.symbols[member.symbol - 1].parent = defaults.symbol;
        defaults.members.push_back(std::move(member));
    }
    for (auto* declarations : {&before, &concept_declaration, &after}) {
        for (auto& declaration : *declarations) declaration.trait.symbol = type.symbol;
    }
    // The trait becomes the concept, keeping its symbol.
    auto& generated = concept_declaration.front();
    for (auto& symbol : program.symbols) {
        if (symbol.parent == generated.symbol) symbol.parent = type.symbol;
        if (symbol.id == generated.symbol) symbol.name.clear();
    }
    program.symbols[type.symbol - 1].kind = declaration_kind::concept_declaration;
    type.kind = declaration_kind::concept_declaration;
    type.trait = {.symbol = type.symbol, .functions = functions, .required = info.required, .associated = associated};
    type.template_parameters = std::move(generated.template_parameters);
    type.body = std::move(generated.body);
    type.members.clear();
    return {std::move(before), std::move(after)};
}

// `geo::Into<int>`, for a diagnostic.
static auto described_bound(const trait_instance& value) -> std::string {
    return unescaped_names(template_instance(
        value.name.starts_with("::") ? value.name.substr(2) : value.name, {}, value.arguments));
}

// Whether `text`, the type of a function's parameter, deduces the template
// parameter `name`: it names it other than in `name::member`.
static auto deduces(std::string_view text, std::string_view name) -> bool {
    for (auto found = text.find(name); found != std::string_view::npos; found = text.find(name, found + 1)) {
        const auto rest = text.substr(found + name.size());
        if (detail::names_word(text.substr(found == 0 ? 0 : found - 1, name.size() + 2), name) &&
            !rest.starts_with("::")) {
            return true;
        }
    }
    return false;
}

// Checks the functions of `type`, an `@impl` of a trait for `instance`, and
// returns a `static_assert` for each whose first parameter's type is spelled
// otherwise, which compares the types, as the compiler sees through aliases.
static auto check_functions(const ir_declaration& type, const std::string& instance,
                            const trait_info* trait, expression_grammar grammar, std::vector<diagnostic>& diagnostics)
    -> std::optional<std::string> {
    const auto instance_type = cpp1_type(instance, grammar);
    const auto message = "the first parameter of this function must have the type the trait is "
        "implemented for, '" + instance + "'";
    auto result = std::string{};
    auto failed = false;
    const auto error = [&](const ir_declaration& member, std::string code, std::string text) {
        add_error(diagnostics, member.span, std::move(code), std::move(text));
        failed = true;
    };
    for (const auto& member : type.members) {
        if (member.is_generated || (member.kind == declaration_kind::type &&
            trait != nullptr &&
            std::ranges::find(trait->associated, member.name, &associated_type::name) != trait->associated.end())) {
            continue;
        }
        if (trait != nullptr && std::ranges::any_of(trait->functions, [&](const trait_function& value) {
                return value.is_constant && value.name == member.name;
            })) {
            if (!is_associated_constant(member) || member.alias.empty()) {
                error(member, impl_member_kind_code, "'" + member.name + "' is a constant of the trait; "
                      "declare it with '==', as in '" + member.name + ": int == 1;'");
            }
            continue;
        }
        const auto is_static = trait != nullptr &&
            std::ranges::any_of(trait->functions, [&](const trait_function& value) {
                return value.is_static && value.name == member.name;
            });
        if (member.kind != declaration_kind::function) {
            error(member, impl_member_kind_code, "an '@impl<Trait, Type>' may only declare functions "
                  "and the associated types and constants of the trait");
        }
        else if (receiver(member) != nullptr) {
            error(member, "impl-this", is_static
                ? "the function '" + member.name + "' of the trait takes no 'this'"
                : "a function of an '@impl<Trait, Type>' takes the instance "
                  "as its first parameter, as in '(x: " + instance + ")', not 'this'");
        }
        else if (is_static) {
        }
        else if (member.parameters.empty() || member.parameters.front().type.is_wildcard() ||
                 std::ranges::any_of(member.template_parameters, [&](const template_parameter& value) {
                     return detail::names_word(member.parameters.front().type.text, value.name);
                 })) {
            error(member, "impl-instance-parameter", message);
        }
        else if (const auto written = render_cpp1_type(member.parameters.front().type, nullptr);
                 written != instance_type) {
            result += std::string{result.empty() ? "" : "\n"} + "static_assert(std::is_same_v<" + written + ", " + instance_type +
                ">, \"" + message + "\");";
        }
    }
    if (failed) return std::nullopt;
    return result;
}

// The functions that `functions` provides and no function of `type` replaces,
// where `type` names the implementing type `self`.
static auto inherited_functions(const std::vector<trait_function>& functions,
                                const ir_declaration& type, const std::string& self)
    -> std::vector<trait_function> {
    auto result = std::vector<trait_function>{};
    for (const auto& function : functions) {
        if (function.is_provided && !function.is_found_by_trait() &&
            std::ranges::none_of(type.members, [&](const ir_declaration& member) {
                return is_named_by(function, member);
            })) {
            result.push_back(with_type_aliases(function, [&](const associated_type& value) {
                return value.is_self() ? self : value.name;
            }));
        }
    }
    return result;
}

// Whether the language applies the operator `function`, a function of `trait`
// for the type `instance`, itself: its operands are fundamental types and
// pointers. `declared` is the trait, whose parameters have their names.
static auto is_built_in(const trait_function& function, const std::string& instance, const trait_info& trait,
                        const trait_info& declared, expression_grammar grammar) -> bool {
    const auto is_scalar = [&](const std::string& type) {
        const auto kind = parse_type(type, {}, grammar).kind;
        return kind == type_kind::fundamental || kind == type_kind::pointer;
    };
    return is_operator_name(function.name) && is_scalar(instance) &&
        std::ranges::all_of(function.parameters, [&](const trait_function::parameter& value) {
            if (value.type.text == associated_type::self_name) return true;
            for (auto index = std::size_t{0}; index < declared.parameters.size(); ++index) {
                if (value.type.text == declared.parameters[index].name) return is_scalar(trait.parameters[index].name);
            }
            return is_scalar(value.type.text);
        });
}

auto apply_impl(ir_program& program, ir_declaration& type, const ir_declaration* parent,
                std::size_t index, bool in_template, const trait_table& traits,
                const experiment_set& experiments, std::vector<diagnostic>& diagnostics)
    -> std::optional<surrounding_declarations> {
    const auto& arguments = type.metafunctions[index].arguments;
    const auto error = [&](std::string code, std::string message) {
        add_error(diagnostics, type.span, std::move(code), std::move(message));
    };
    if (arguments.empty() || arguments.size() > 2) {
        error(impl_arguments_code, "'@impl' takes a trait, as in '@impl<Shape>', or a trait and "
              "the type that implements it, as in '@impl<Shape, Circle>'");
        return std::nullopt;
    }
    const auto is_external = arguments.size() == 2;
    // An external implementation, which gets no other generated members.
    const auto failed = is_external ? std::optional{surrounding_declarations{}} : std::nullopt;
    const auto* trait = traits.named_by(type, index);
    // A trait this translation unit does not declare is checked as a concept.
    if (const auto found = traits.misapplied.find({type.symbol, index}); found != traits.misapplied.end()) {
        error(impl_arguments_code, found->second);
        return failed;
    }
    if (trait == nullptr && !traits.undeclared.contains({type.symbol, index})) {
        error("impl-not-trait", "'" + unescaped_names(arguments[0].text) +
              "' does not name a trait declared in this translation unit");
        return failed;
    }
    const auto is_template = in_template || !type.template_parameters.empty();
    if (is_template && (in_template ? is_external || trait == nullptr : trait == nullptr)) {
        error("impl-template-type", is_external && in_template
            ? "an '@impl<Trait, Type>' cannot be in a template"
            : is_external ? "an '@impl<Trait, Type>' that is a template must name a trait, not a concept"
            : "a template type, or a type in a template, cannot be checked against a concept");
        return failed;
    }
    if (is_external && type.metafunctions.size() != 1) {
        error(impl_arguments_code, "a type declared with '@impl<Trait, Type>' implements one trait, "
              "and takes no other metafunction");
        return failed;
    }
    if (is_external && parent != nullptr && parent->kind != declaration_kind::namespace_node) {
        error(impl_scope_code, "an '@impl<Trait, Type>' must be declared at namespace scope");
        return failed;
    }
    const auto instance = is_external ? unescaped_names(arguments[1].text) : type.name;
    if (traits.repeated.contains({type.symbol, index})) {
        error(impl_repeated_code, "'" + trait->described() + "' is already implemented for '" + instance + "'");
        return failed;
    }
    auto deduced_by_type = true;
    for (const auto& parameter : type.template_parameters) {
        if (!is_external) break;
        if (parse_type(arguments[1].text).text == parameter.name &&
            detail::qualifier_name(qualified_name(program, type.symbol)) != detail::qualifier_name(trait->qualified_name)) {
            error(impl_scope_code, "an implementation of '" + trait->described() + "' for every type '" + parameter.name +
                  "' must be declared in the namespace of the trait");
            return failed;
        }
        const auto deduced = deduces(arguments[1].text, parameter.name);
        deduced_by_type = deduced_by_type && deduced;
        if (!deduced && !deduces(arguments[0].text, parameter.name)) {
            error("impl-template-parameter", "the template parameter '" + parameter.name + "' of '" + type.name +
                  "' must be named by '" + unescaped_names(arguments[0].text) + "' or '" + instance +
                  "', which tell its value");
            return failed;
        }
    }
    if (traits.foreign.contains(type.symbol)) {
        error(impl_scope_code, "an implementation of '" + trait->described() + "' for '" + instance +
              "' must be declared in the namespace of the trait or of the type");
        return failed;
    }
    if (is_external) {
        auto parsed = parse_generated_members("__cpp2_type: type == " + arguments[1].text + ";", type,
                                              program, type.span, experiments);
        if (!parsed.error.empty()) {
            error(impl_arguments_code, "'" + instance + "' is not a type: " + parsed.error);
            return failed;
        }
        const auto same_types = check_functions(type, instance,
                                                trait, program.grammar, diagnostics);
        if (!same_types) return failed;
        if (!is_template) type.trailing_cpp1 += *same_types;
        else if (!same_types->empty()) add_cpp1_member(program, type, "same_types", *same_types);
        std::ranges::move(parsed.members, std::back_inserter(type.members));
    }
    for (const auto& value : trait == nullptr ? std::vector<associated_type>{} : trait->associated) {
        if (value.is_self() || std::ranges::any_of(type.members, [&](const ir_declaration& member) {
                return member.kind == declaration_kind::type && member.name == value.name;
            })) {
            continue;
        }
        if (value.has_default) {
            auto self = is_external ? arguments[1].text : type.name;
            if (!is_external && !type.template_parameters.empty()) {
                auto names = std::vector<std::string>{};
                for (const auto& parameter : type.template_parameters) {
                    names.push_back(parameter.name + (parameter.is_variadic ? "..." : ""));
                }
                self = template_instance(type.name, {}, names);
            }
            auto parsed = parse_generated_members(value.name + ": type == " + template_instance(
                trait_names::default_type(value.trait.name, value.name), self, value.trait.arguments) + ";",
                type, program, type.span, experiments);
            std::ranges::move(parsed.members, std::back_inserter(type.members));
            continue;
        }
        error("impl-associated-type", "'" + trait->name + "' has the associated type '" + value.name +
              "'; declare it in '" + type.name + "', as in '" + value.name + ": type == int;'");
        return failed;
    }
    // The checks of the implementation; of a template, for the archetypes of the
    // traits that bound its parameters.
    auto parameters = std::vector<std::string>{};
    for (const auto& parameter : type.template_parameters) parameters.push_back(parameter.name);
    const auto found_archetypes = traits.archetypes.find(type.symbol);
    const auto archetypes = found_archetypes == traits.archetypes.end() ? std::vector<std::string>{}
                                                                        : found_archetypes->second;
    const auto with_archetypes = [&](const auto& text) {
        return archetypes.empty() ? text : with_names_replaced(text, parameters, archetypes);
    };
    const auto implementing = qualified_name(program, type.symbol) +
        (archetypes.empty() ? "" : "<" + joined_arguments(archetypes) + ">");
    const auto checked = !is_external ? implementing
        : archetypes.empty() ? implementing + "::__cpp2_type"
        : cpp1_type(with_archetypes(arguments[1].text), program.grammar);
    const auto check = [&](const std::string& condition, const std::string& message) {
        if (is_template && archetypes.empty()) return;
        type.trailing_cpp1 += (type.trailing_cpp1.empty() ? "" : "\n") +
            std::string{"static_assert("} + condition + ", \"" + message + "\");";
    };
    if (trait == nullptr) {
        const auto named = parse_type(arguments.front().text, {}, program.grammar);
        check(cpp1_instance({name_without_arguments(named), arguments_of(named)}, program.grammar, checked),
              instance + " does not satisfy " + unescaped_names(arguments[0].text));
    }
    // A function that two of its traits have must be the type's own.
    for (auto earlier = std::size_t{0}; trait != nullptr && !is_external && earlier < index; ++earlier) {
        const auto* other = traits.named_by(type, earlier);
        if (other == nullptr) continue;
        for (const auto& function : own_of(trait->functions, trait->qualified_name)) {
            const auto same = std::ranges::find_if(other->functions, [&](const trait_function& value) {
                return is_named_by(value, function.name, function.parameters.size()) &&
                    value.trait.name == other->qualified_name;
            });
            if (same == other->functions.end() || same->is_found_by_trait() || function.is_found_by_trait() ||
                !(same->is_provided || function.is_provided) ||
                std::ranges::any_of(type.members, [&](const ir_declaration& member) {
                    return !member.is_generated && is_named_by(function, member);
                })) {
                continue;
            }
            error("impl-function-conflict", "'" + instance + "' implements both '" + other->described() +
                  "' and '" + trait->described() + "', which have a function '" + function.name +
                  "'; declare the one to use in '" + instance + "'");
            return std::nullopt;
        }
    }
    auto generated = std::string{};
    if (trait != nullptr) {
        const auto described = trait->described();
        // `Trait_calls<type, T>` for the name `Trait_calls`.
        const auto instance_for = [&](const std::string& name, const std::string& instance_type) {
            return cpp1_instance({name, with_archetypes(trait->arguments())}, program.grammar, instance_type);
        };
        const auto calls = instance_for(trait_names::calls(trait->qualified_name), checked) + "::";
        const auto own = own_of(trait->functions, trait->qualified_name);
        check(instance_for(trait_names::implemented(trait->qualified_name), checked), "an implementation of '" + described +
              "' for '" + (is_external ? instance : type.name) + "' must be " +
              (is_external ? "declared in the namespace of the trait or of the type, and be " : "") +
              "the only one that matches the type");
        for (const auto& value : trait->parameters) {
            if (value.bound.name.empty()) continue;
            const auto bound = trait_instance{value.bound.name,
                with_associated_types(value.bound.arguments, trait->associated, checked)};
            check(cpp1_instance(bound, program.grammar, cpp1_type(with_archetypes(value.name), program.grammar)),
                  "'" + value.name + "' does not satisfy '" + described_bound(value.bound) +
                  "', as the trait '" + trait->name + "' requires");
        }
        for (const auto& value : trait->required) {
            check(cpp1_instance({value.name, with_associated_types(value.arguments, trait->associated, checked)},
                                program.grammar, checked), "'" + instance + "' implements '" + described +
                  "', so it must also implement '" + described_bound(value) + "'");
        }
        for (const auto& value : trait->associated) {
            if (value.bound.name.empty() || value.trait.name != trait->qualified_name) continue;
            check(calls + bound_name(value) + "()", "the associated type '" + value.name + "' of '" + instance +
                  "' does not satisfy '" + described_bound(value.bound) +
                  "', as the trait '" + trait->name + "' requires");
        }
        for (const auto& function : own) {
            check(calls + trait_names::has(function.index) + "()", "'" + instance +
                  "' does not have the " + (function.is_constant ? "constant" : "function") + " '" + function.name +
                  "' of the trait '" + described + "'");
        }
        const auto& declared = traits.traits.at(trait->symbol);
        const auto is_types_own = [&](const trait_function& function) {
            return is_external && (is_member_operator(function.name) ||
                                   is_built_in(function, instance, *trait, declared, program.grammar));
        };
        for (const auto& member : type.members) {
            const auto function = std::ranges::find_if(own, [&](const trait_function& value) {
                return is_named_by(value, member);
            });
            if (member.is_generated || function == own.end() || !is_types_own(*function)) continue;
            add_error(diagnostics, member.span, "impl-operator", is_member_operator(function->name)
                ? "only the type itself can have an '" + function->name + "', which is a member function in Cpp1"
                : "'" + instance + "' has an '" + function->name + "' of its own, which '@impl' cannot "
                  "replace; leave it out of this implementation");
        }
        for (const auto& function : inherited_functions(own, type, is_external ? "__cpp2_type" : type.name)) {
            if (std::ranges::any_of(own, [&](const trait_function& value) {
                    return value.index == function.index && is_types_own(value);
                })) {
                continue;
            }
            for (const auto& base : type.members) {
                // `Trait_calls` of a base that implements no trait has no associated types.
                if (is_external || !trait->associated.empty() || base.name != "this" || base.is_generated) continue;
                const auto base_type = render_cpp1_type(base.type, nullptr);
                check(instance_for(trait_names::implemented(trait->qualified_name), base_type) + " || !" +
                      instance_for(trait_names::calls(trait->qualified_name), base_type) + "::" +
                      member_name(function) + "()", "'" + instance + "' has a function '" +
                      function.name + "' from '" + base.type.text + "' and another from the trait '" +
                      described + "'; declare the one to use");
            }
            const auto call = [&](const std::string& object) {
                return body(function, call_of(function, is_external ? arguments[1].text : type.name,
                                              default_name(function), object));
            };
            generated += (is_external ? implementation_name(function.name) : function.name) + ": " + (is_external
                ? "(" + after_object(function, std::string{function.is_inout ? "inout" : "in_ref"} +
                      " __cpp2_self: " + arguments[1].text, parameter_list(function, true)) + ")" + return_list(function) +
                      call(trait_names::object)
                : signature(function, "", true) + call("this"));
        }
        if (!is_external) add_implementations(program, type, {{trait->qualified_name, trait->arguments()}}, false);
    }
    if (is_external && !archetypes.empty()) {
        for (const auto& member : type.members) {
            if (member.kind != declaration_kind::function || member.is_generated || !member.template_parameters.empty() ||
                std::ranges::count(type.members, member.name, &ir_declaration::name) != 1) {
                continue;
            }
            check("(static_cast<void>(&" + cpp1_type(implementing, program.grammar) + "::" +
                  cpp1_identifier(implementation_name(member.name)) + "), true)", "the body of " + member.name + " is checked against " +
                  implementing);
        }
    }
    auto parsed = parse_generated_members(generated, type, program, type.span, experiments);
    if (!parsed.error.empty()) {
        error(trait_generated_code_code, internal_error_message(
            "'@impl' generated code that is not valid Cpp2 (" + parsed.error + ")") + ":\n" +
            generated);
        return failed;
    }
    std::ranges::move(parsed.members, std::back_inserter(type.members));
    if (!is_external || trait == nullptr) return failed;
    for (auto& member : type.members) {
        if (member.kind != declaration_kind::function || !is_operator_name(member.name)) continue;
        member.name = implementation_name(member.name);
        program.symbols[member.symbol - 1].name = member.name;
    }
    const auto applied = trait_instance{trait->qualified_name, trait->arguments()};
    // A template deduces its arguments from the types of the trait's archetype
    // and of the type it is for; `Trait_any` tells none.
    auto head = std::string{};
    for (const auto& parameter : type.template_parameters) {
        const auto& kind = parameter.constraint.empty() ? parameter.type : parameter.constraint;
        head += (head.empty() ? "" : ", ") + parameter.name + (parameter.is_variadic ? "..." : "") +
            ": " + (kind.empty() ? "type" : kind.text);
    }
    auto names = std::vector<std::string>{};
    for (const auto& parameter : type.template_parameters) {
        names.push_back(parameter.name + (parameter.is_variadic ? "..." : ""));
    }
    const auto functions = template_instance(type.name, {}, names);
    const auto implemented_for = is_template ? arguments[1].text : type.name + "::__cpp2_type";
    const auto declared = [&](const std::string& argument) {
        return "__cpp2_implements: <" + (is_template ? head : "__cpp2_unused...: type") + "> (_: " + argument +
            ", _: *const " + implemented_for + ", _: " +
            implementation_tag(qualified_name(program, type.symbol)) + ") -> " +
            implementation_type(applied, functions, template_instance(
                trait_names::calls(applied.name), implemented_for, applied.arguments)) +
            (type.requires_clause.empty() ? "" : " requires " + type.requires_clause.source()) + " = ();\n";
    };
    auto after = parse_declarations(
        declared("*const " + template_instance(trait_names::archetype(applied.name), {}, applied.arguments)) +
            (applied.arguments.empty() || !deduced_by_type ? "" : declared("*const " + trait_names::any(applied.name))),
        parent, type, program, experiments, diagnostics);
    for (auto& declaration : after) {
        declaration.trait = {.symbol = trait->symbol, .implementation = type.symbol};
    }
    // The checks need the declaration of `__cpp2_implements`.
    if (!after.empty()) after.front().trailing_cpp1 = std::exchange(type.trailing_cpp1, {});
    return surrounding_declarations{{}, std::move(after)};
}

auto check_trait_uses(ir_program& program, const trait_table& traits,
                      std::vector<diagnostic>& diagnostics) -> void {
    if (traits.traits.empty()) return;
    const auto scopes = scope_model{program};
    const auto trait_at = [&](const type_id& type, scope_point point) -> const trait_info* {
        if (type.kind != type_kind::name || !point.valid()) return nullptr;
        const auto* entry = scopes.lookup(name_without_arguments(type), point);
        if (entry != nullptr) entry = scopes.resolve(*entry);
        if (entry == nullptr) return nullptr;
        const auto found = traits.traits.find(entry->symbol);
        return found == traits.traits.end() ? nullptr : &found->second;
    };
    // A trait named as `type` or as a type within it, as in `*Shape` or
    // `std::vector<Shape>`, but not as the constraint of `_ is Shape` or in
    // the value `Shape<C>`. A diagnostic is at the innermost source span
    // around the trait, `span` where the types have none.
    const auto check_type = [&](const auto& self, const type_id& type, source_span span,
                                scope_point point) -> void {
        if (type.span.begin.line != 0) span = type.span;
        const auto* trait = trait_at(type, point);
        const auto arguments = trait == nullptr ? std::vector<std::string>{}
            : with_defaults(arguments_of(type), *trait, std::string{associated_type::self_name});
        if (trait != nullptr && arguments.size() == trait->parameters.size()) {
            add_error(diagnostics, span, "trait-as-type", "'" + type.text + "' is a trait, not a type; " +
                (trait->not_dyn().empty() ? "use '" + template_instance(trait_names::dyn(trait->name), {}, arguments) +
                                                "' for a value of any type satisfying it, or " : "") +
                "constrain a template parameter with it");
            return;
        }
        // `dyn_Shape`, where the trait `Shape` has none.
        if (type.kind == type_kind::name && !type.components.empty() &&
            type.components.back().identifier.starts_with(trait_names::dyn_prefix) && point.valid() &&
            scopes.lookup(name_without_arguments(type), point) == nullptr) {
            auto named = type;
            named.components.back().identifier.erase(0, trait_names::dyn_prefix.size());
            const auto* erased = trait_at(named, point);
            if (erased != nullptr && !erased->not_dyn().empty()) {
                add_error(diagnostics, span, "trait-not-dyn", "the trait '" + erased->name + "' has no '" +
                          type.components.back().identifier + "', since " + erased->not_dyn());
                return;
            }
        }
        if (type.kind == type_kind::deduced) return;
        for (const auto& component : type.components) {
            for (const auto& argument : component.arguments) self(self, argument, span, point);
        }
        for (const auto& child : type.children) self(self, child, span, point);
    };
    // Whether the function visited is checked against the archetypes of its
    // template parameters, which so have only the traits' associated types.
    auto uses_archetypes = false;
    const auto check_associated = [&](const auto& self, const type_id& type, source_span span,
                                      scope_point point) -> void {
        if (type.span.begin.line != 0) span = type.span;
        const auto* parameter = type.kind == type_kind::name && type.components.size() > 1 && !type.is_global
            ? scopes.lookup(type.components.front().identifier, point) : nullptr;
        const auto* trait = parameter == nullptr ? nullptr : trait_at(parameter->concept_type, parameter->point());
        if (trait != nullptr && trait_lookup{scopes}.associated_types(type, point).empty()) {
            add_error(diagnostics, span, "trait-associated-type", "the trait '" + trait->name +
                      "', which constrains '" + parameter->name + "', has no associated type '" +
                      type.components[1].identifier + "'");
        }
        for (const auto& component : type.components) {
            for (const auto& argument : component.arguments) self(self, argument, span, point);
        }
        for (const auto& child : type.children) self(self, child, span, point);
    };
    const auto check = [&](const type_id& type, const source_span& span, scope_point point) {
        check_type(check_type, type, span, point);
        if (uses_archetypes) check_associated(check_associated, type, span, point);
    };
    // The qualified and the plain names of the archetypes of the traits
    // constraining every template parameter of `function`, when no parameter
    // adds an implicit one; empty otherwise.
    const auto archetypes = [&](const ir_declaration& function)
        -> std::pair<std::string, std::string> {
        auto result = std::pair<std::string, std::string>{};
        const auto point = scopes.inside(function.symbol);
        // The parameters before each, which its trait's arguments may name.
        auto names = std::vector<std::string>{};
        auto archetypes = std::vector<std::string>{};
        for (const auto& parameter : function.template_parameters) {
            const auto* trait = parameter.is_variadic ? nullptr : trait_at(parameter.type, point);
            if (trait == nullptr || !has_archetypes(*trait)) return {};
            const auto declared = with_defaults(arguments_of(parameter.type), *trait, parameter.name);
            // An archetype cannot be an argument of itself.
            if (std::ranges::any_of(declared, [&](const auto& value) { return detail::names_word(value, parameter.name); })) return {};
            const auto arguments = with_names_replaced(declared, names, archetypes);
            names.push_back(parameter.name);
            archetypes.push_back(template_instance(trait_names::archetype(trait->qualified_name), {}, arguments));
            const auto separator = result.first.empty() ? "" : ", ";
            result.first += separator + cpp1_instance({trait_names::archetype(trait->qualified_name), arguments}, program.grammar);
            result.second += separator + template_instance(trait_names::archetype(trait->name), {}, arguments);
        }
        const auto deduced = std::any_of(function.parameters.begin(), function.parameters.end(),
            [](const parameter& value) { return value.type.is_wildcard() || value.is_variadic; });
        return deduced ? std::pair<std::string, std::string>{} : result;
    };
    const auto visit = [&](const auto& self, std::vector<ir_declaration>& declarations) -> void {
        for (auto& declaration : declarations) {
            if (declaration.is_generated) continue;
            self(self, declaration.members);
            if (declaration.kind == declaration_kind::type && !declaration.alias.empty()) {
                const auto at = declaration.alias.begin()
                    ? source_span{*declaration.alias.begin(), declaration.span.end}
                    : declaration.span;
                check(parse_type(declaration.alias.source(), at, program.grammar), at, scopes.outside(declaration.symbol));
            }
            if (declaration.kind != declaration_kind::function &&
                declaration.kind != declaration_kind::object) {
                continue;
            }
            const auto checked_with = declaration.kind != declaration_kind::function || declaration.is_type_member ||
                    declaration.template_parameters.empty() || !declaration.requires_clause.empty()
                ? std::pair<std::string, std::string>{} : archetypes(declaration);
            uses_archetypes = !checked_with.first.empty();
            const auto inside = scopes.inside(declaration.symbol);
            check(declaration.type, declaration.span, inside);
            for (const auto& parameter : declaration.parameters) {
                check(parameter.type, parameter.name_span, inside);
            }
            if (declaration.function_statements) {
                ir_detail::visit_statements(declaration.function_statements->statements,
                    [&](const statement& value) {
                        if (value.kind != statement_kind::declaration_statement) return;
                        const auto& form = value.as<statement::declaration_form>();
                        if (form.declaration) {
                            check(form.declaration->type, value.span, scopes.at(value));
                        }
                    });
            }
            if (checked_with.first.empty()) continue;
            // Its overloads, also in another block of a reopened namespace.
            if (scopes.lookup_overloads(declaration.name, scopes.outside(declaration.symbol))
                    .size() != 1) {
                continue;
            }
            // A space keeps `operator<` apart from the template argument list.
            declaration.trailing_cpp1 = "static_assert((static_cast<void>(&" +
                declaration.name + (declaration.name.ends_with('<') ? " <" : "<") + checked_with.first +
                ">), true), \"the body of " +
                declaration.name + " is checked against " + checked_with.second + "\");";
        }
    };
    visit(visit, program.declarations);
}

auto declare_trait_operators(ir_program& program, const trait_table& traits, const experiment_set& experiments,
                             std::vector<diagnostic>& diagnostics) -> void {
    if (std::ranges::none_of(traits.traits, [](const auto& trait) {
            return std::ranges::any_of(trait.second.functions, [](const trait_function& value) {
                return is_operator_name(value.name) && !is_member_operator(value.name);
            });
        })) {
        return;
    }
    const auto scopes = scope_model{program};
    // The operators declared in each namespace.
    auto declared = std::set<std::string>{};
    // `using ::lib::operator+;` for each operator of the traits in scope in
    // `declaration`, but not where it is, in the namespace `enclosing`.
    const auto missing = [&](const ir_declaration& declaration, const std::string& enclosing) {
        const auto outside = scopes.outside(declaration.symbol);
        auto result = std::string{};
        const auto add = [&](std::string_view name, scope_point point) {
            const auto* found = scopes.lookup(name, point);
            if (found == nullptr) return;
            const auto trait = traits.traits.find(scopes.resolve(*found)->symbol);
            if (trait == traits.traits.end()) return;
            for (const auto& function : trait->second.functions) {
                if (!is_operator_name(function.name) || is_member_operator(function.name)) continue;
                const auto name = std::string{detail::qualifier_name(function.trait.name)} + "::" + function.name;
                const auto* visible = scopes.lookup(function.name, outside);
                if ((visible == nullptr || scopes.qualified_name(*visible) != name) &&
                    declared.insert(enclosing + " " + name).second) {
                    result += "using " + name + ";\n";
                }
            }
        };
        const auto add_bound = [&](const type_id& type, scope_point point) {
            if (type.kind == type_kind::name) add(name_without_arguments(type), point);
        };
        ir_detail::visit_declarations(std::span{&declaration, 1}, [&](const ir_declaration& value) {
            if (value.kind == declaration_kind::using_declaration) add(value.using_name, scopes.outside(value.symbol));
            const auto inside = scopes.inside(value.symbol);
            for (const auto& parameter : value.template_parameters) {
                const auto* entry = scopes.lookup(parameter.name, inside);
                if (entry == nullptr) continue;
                add_bound(entry->concept_type, inside);
                for (const auto& required : entry->required) add_bound(required, inside);
            }
            for (const auto& parameter : value.parameters) {
                if (const auto* constraint = parameter.type.constraint()) add_bound(*constraint, inside);
            }
            if (!value.function_statements) return;
            ir_detail::visit_statements(value.function_statements->statements, [&](const statement& inner) {
                if (inner.kind == statement_kind::using_declaration) {
                    add(inner.as<statement::using_form>().name, scopes.at(inner));
                }
            });
        });
        return result;
    };
    // `scopes` is of the program as it is, so each text is made before any is inserted.
    auto texts = std::map<symbol_id, std::string>{};
    const auto find = [&](const auto& self, const std::vector<ir_declaration>& declarations,
                          const std::string& enclosing) -> void {
        for (const auto& declaration : declarations) {
            if (declaration.is_generated) continue;
            if (declaration.kind == declaration_kind::namespace_node) {
                self(self, declaration.members, enclosing + "::" + declaration.name);
            } else if (auto text = missing(declaration, enclosing); !text.empty()) {
                texts.emplace(declaration.symbol, std::move(text));
            }
        }
    };
    find(find, program.declarations, {});
    const auto insert = [&](const auto& self, std::vector<ir_declaration>& declarations,
                            const ir_declaration* parent) -> void {
        for (auto index = std::size_t{0}; index < declarations.size(); ++index) {
            auto& declaration = declarations[index];
            if (declaration.is_generated) continue;
            if (declaration.kind == declaration_kind::namespace_node) self(self, declaration.members, &declaration);
            const auto text = texts.find(declaration.symbol);
            if (text == texts.end()) continue;
            auto added = parse_declarations(text->second, parent, declaration, program, experiments, diagnostics);
            const auto count = added.size();
            declarations.insert(declarations.begin() + static_cast<std::ptrdiff_t>(index),
                                std::make_move_iterator(added.begin()), std::make_move_iterator(added.end()));
            index += count;
        }
    };
    insert(insert, program.declarations, nullptr);
}

}
