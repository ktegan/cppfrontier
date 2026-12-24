#include "trait_metafunction.hpp"

#include <algorithm>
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
#include "generated_members.hpp"
#include "ir_walk.hpp"
#include "scope_model.hpp"

namespace cppfrontier {

namespace {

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

// `Item: type;` or `Item: Show;` in a trait.
auto is_associated_type(const ir_declaration& member) -> bool {
    return member.is_associated_type ||
        (member.kind == declaration_kind::object && member.name != "this" &&
         member.type.kind == type_kind::name && member.body.empty());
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

auto argument_name(std::size_t index) -> std::string {
    return std::string{generated_name_prefix} + "arg" + std::to_string(index);
}

// `, inout __cpp2_arg0: T, ...`, or with each parameter but an `out` one,
// which must be named, unnamed as `_`.
auto parameter_list(const trait_function& function, bool named) -> std::string {
    auto result = std::string{};
    for (auto index = std::size_t{0}; index < function.parameters.size(); ++index) {
        const auto& value = function.parameters[index];
        result += ", " + keyword(value.passing) +
            (named || value.passing == passing_style::out ? argument_name(index) : "_") + ": " +
            value.type;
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
        function.return_type;
}

// `(inout this, k: int) -> T`, with `specifier` before `this`.
auto signature(const trait_function& function, std::string_view specifier, bool named)
    -> std::string {
    return "(" + std::string{specifier} + (function.is_inout ? "inout " : "") + "this" +
        parameter_list(function, named) + ")" + return_list(function);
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

// The functions that the trait `type`, `trait` when qualified, declares, or
// nothing after a diagnostic.
auto declared_functions(const ir_declaration& type, const std::string& trait,
                        std::vector<diagnostic>& diagnostics)
    -> std::optional<std::vector<trait_function>> {
    const auto error = [&](const source_span& span, std::string code, std::string message) {
        add_error(diagnostics, span, std::move(code), std::move(message));
    };
    auto failed = false;
    auto functions = std::vector<trait_function>{};
    if (!type.template_parameters.empty()) {
        error(type.span, "trait-template", "a trait cannot be a template");
        failed = true;
    }
    for (const auto& member : type.members) {
        if (member.is_generated || is_required_trait(member)) continue;
        if (is_associated_type(member)) {
            if (member.template_parameters.empty() && member.metaclasses.empty() && !member.is_final) continue;
            error(member.span, "trait-member-kind", "an associated type of a trait cannot be a "
                  "template or 'final', or have metafunctions");
            failed = true;
            continue;
        }
        if (member.kind != declaration_kind::function) {
            error(member.span, "trait-member-kind", "a trait may only declare functions, "
                  "associated types, as in 'Item: type;', and the traits it requires, as in "
                  "'this: Shape;'");
            failed = true;
            continue;
        }
        if (!member.contracts.empty()) {
            error(member.span, "trait-function-contract", "a trait function cannot have contracts");
            failed = true;
        }
        const auto* self = receiver(member);
        if (self == nullptr ||
            (self->passing != passing_style::in && self->passing != passing_style::inout)) {
            error(member.span, "trait-function-this",
                  "a trait function must take 'this' or 'inout this'");
            failed = true;
            continue;
        }
        // `operator+` or another operator function.
        const auto is_operator = member.name.starts_with("operator") &&
            member.name.size() > 8 && member.name[8] != '_' &&
            std::isalnum(static_cast<unsigned char>(member.name[8])) == 0;
        if (!member.template_parameters.empty() || is_operator) {
            error(member.span, "trait-function-form",
                  "a trait function cannot be a template or an operator function");
            failed = true;
            continue;
        }
        auto function = trait_function{};
        function.name = member.name;
        function.is_provided = !member.body.empty() || member.function_statements;
        function.trait = trait;
        function.index = functions.size();
        function.is_inout = self->passing == passing_style::inout;
        const auto form = return_form_of(member);
        if ((form == return_form::declared && member.named_returns.empty()) ||
            form == return_form::declared_forwarding) {
            function.returns_forward = form == return_form::declared_forwarding;
            if (!member.type.is_void()) function.return_type = member.type.text;
            function.return_combines = find_type_operator(member.type) != nullptr;
        }
        else if (form != return_form::implicit_void) {
            error(member.span, "trait-deduced-return",
                  "a trait function must return void, or declare its return type with '-> T' "
                  "or '-> forward T'");
            failed = true;
            continue;
        }
        for (auto index = std::size_t{1}; index < member.parameters.size(); ++index) {
            const auto& parameter = member.parameters[index];
            if (parameter.type.is_wildcard() || parameter.is_variadic ||
                parameter.passing == passing_style::forward) {
                error(parameter.name_span, "trait-generic-parameter",
                      "a trait function parameter must have a declared type and cannot be "
                      "'forward'");
                failed = true;
                continue;
            }
            if (!parameter.default_value.empty()) {
                error(parameter.name_span, "trait-default-argument",
                      "a trait function parameter cannot have a default argument");
                failed = true;
            }
            function.parameters.push_back({parameter.passing, parameter.type.text,
                cpp1_parameter(parameter.type, parameter.passing, function.parameters.size())});
        }
        functions.push_back(std::move(function));
    }
    if (failed) return std::nullopt;
    return functions;
}

// The alias, in `Trait_types` of the trait declaring `function`, of the type of
// its parameter `index`, or of its result without one. It names the type in any
// scope.
auto type_alias(const trait_function& function, std::optional<std::size_t> index = {})
    -> std::string {
    return std::string{generated_name_prefix} + "type_" + std::to_string(function.index) + "_" +
        (index ? std::to_string(*index) : "result");
}

// `function` with its types named by their aliases, as another scope names
// them, where `name` names an associated type.
template <typename Name>
auto with_type_aliases(trait_function function, const Name& name) -> trait_function {
    auto scope = function.trait + "_types";
    if (!function.associated.empty()) {
        auto arguments = std::string{};
        for (const auto& value : function.associated) {
            arguments += (arguments.empty() ? "" : ", ") + name(value);
        }
        scope = "type " + scope + "<" + arguments + ">";
    }
    scope += "::";
    if (!function.return_type.empty()) function.return_type = scope + type_alias(function);
    function.return_combines = false;
    for (auto index = std::size_t{0}; index < function.parameters.size(); ++index) {
        auto& parameter = function.parameters[index];
        parameter.type = scope + type_alias(function, index);
        parameter.cpp1 = cpp1_parameter(parse_type(parameter.type), parameter.passing, index);
    }
    return function;
}

// `Item` where the scope declares the associated type `Item`.
auto declared_name(const associated_type& value) -> std::string {
    return value.name;
}

// The associated type `value` of the type `type`, `::Iterator_Item<T>`.
auto type_of(const associated_type& value, const std::string& type) -> std::string {
    return value.alias + "<" + type + ">";
}

// The declarations of the names of `associated`, those of `type`.
auto associated_aliases(const std::vector<associated_type>& associated, const std::string& type)
    -> std::string {
    auto result = std::string{};
    for (const auto& value : associated) {
        result += "    " + value.name + ": type == " + type_of(value, type) + ";\n";
    }
    return result;
}

// ` <__cpp2_Item, ...>`, a template parameter for each of `associated`, and
// the declarations of their names.
auto associated_parameters(const std::vector<associated_type>& associated)
    -> std::pair<std::string, std::string> {
    auto result = std::pair<std::string, std::string>{};
    for (const auto& value : associated) {
        const auto name = std::string{generated_name_prefix} + value.name;
        result.first += (result.first.empty() ? " <" : ", ") + name;
        result.second += "    " + value.name + ": type == " + name + ";\n";
    }
    if (!result.first.empty()) result.first += ">";
    return result;
}

auto default_name(const trait_function& function) -> std::string {
    return std::string{generated_name_prefix} + "default_" + std::to_string(function.index);
}

// `::geo::Shape_calls<T>::name(object, arguments...)`.
auto call_of(const trait_function& function, const std::string& type, const std::string& name,
             const std::string& object) -> std::string {
    const auto arguments = argument_list(function);
    return function.trait + "_calls<" + type + ">::" + name + "(" + object +
        (arguments.empty() ? "" : ", " + arguments) + ")";
}

auto calls_name(const trait_function& function) -> std::string {
    return std::string{generated_name_prefix} + "call_" + std::to_string(function.index);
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

// The functions among `functions` that `trait` declares itself.
auto own_functions(const std::vector<trait_function>& functions, const std::string& trait)
    -> std::vector<trait_function> {
    auto result = functions;
    std::erase_if(result, [&](const trait_function& value) { return value.trait != trait; });
    return result;
}

// `Trait_types`, whose aliases name the types of the functions the trait
// declares, a template for the trait's associated types.
auto render_types(const std::string& name, const std::vector<trait_function>& functions,
                  const std::vector<associated_type>& associated) -> std::string {
    const auto [parameters, aliases] = associated_parameters(associated);
    auto result = name + "_types: @cpp1_rule_of_zero" + parameters + " type = {\n" + aliases;
    for (const auto& function : functions) {
        if (!function.return_type.empty()) {
            result += "    " + type_alias(function) + ": type == " + function.return_type + ";\n";
        }
        for (auto index = std::size_t{0}; index < function.parameters.size(); ++index) {
            result += "    " + type_alias(function, index) + ": type == " +
                function.parameters[index].type + ";\n";
        }
    }
    return result + "}\n";
}

// The implementation that an `@impl<Trait, T>` declares, as the type of the
// result of `__cpp2_implements`, in terms of pointers to the trait's archetype
// and to `T`. For a type that implements the trait by its own members, that type.
auto implementation(const std::string& trait, const std::string& type) -> std::string {
    return "decltype(__cpp2_implements(" + trait + ", " + type + "))::type";
}

// A forwarded result of `function`, whose type is named `type`, is an lvalue,
// const unless `this` is `inout`, as a member function returning `forward`
// returns it.
auto forwarded_type(const trait_function& function, const std::string& type) -> std::string {
    return function.is_inout ? type : "std::add_const_t<" + type + ">";
}

// `: (inout __cpp2_self: __cpp2_T, ...) -> T`, for a function of `Trait_calls`
// or `Trait_functions`.
auto self_signature(trait_function function) -> std::string {
    if (function.returns_forward) {
        function.return_type = forwarded_type(function, function.return_combines && !function.is_inout
            ? "type (" + function.return_type + ")" : function.return_type);
    }
    return std::string{"("} + (function.is_inout ? "inout" : "in_ref") +
        " __cpp2_self: __cpp2_T" + parameter_list(function, true) + ")" + return_list(function);
}

auto bound_name(const associated_type& value) -> std::string {
    return std::string{generated_name_prefix} + "bound_" + value.name;
}

// `Trait_implemented: <T> concept`, whether an `@impl` of the trait for `T` is
// declared, and `Trait_Item: <T> type` for each associated type `Item`, the
// type it is for a `T` that implements the trait.
auto render_implementation(const std::string& name, const std::vector<associated_type>& associated)
    -> std::string {
    const auto type = std::string{"std::remove_cvref_t<__cpp2_T> const*"};
    auto result = name + "_implemented: <__cpp2_T> concept = requires (" + name +
        "_archetype const* __cpp2_trait, " + type + " __cpp2_type) "
        "{ __cpp2_implements(__cpp2_trait, __cpp2_type); };\n";
    for (const auto& value : associated) {
        result += name + "_" + value.name + ": <__cpp2_T> type == type " +
            implementation("std::declval<" + name + "_archetype const*>()",
                           "std::declval<" + type + ">()") + "::" + value.name + ";\n";
    }
    return result;
}

// `Trait_calls: <T> type`, by which the trait's functions are called on a `T`:
// `__cpp2_bound_Item()` is whether the associated type `Item` satisfies its
// bound, `__cpp2_member_i()` whether `T` has the function `i` as a member,
// `__cpp2_has_i()` whether it has it as the trait declares it, as a member or
// in its `@impl<Trait, T>`, `__cpp2_call_i` calls it, and
// `__cpp2_default_i` calls the body the trait provides for the function `i`.
// A return type with a type operator is marked a type in a template argument.
auto render_calls(const std::string& name, const std::vector<trait_function>& functions,
                  const std::vector<associated_type>& associated,
                  const std::vector<associated_type>& own) -> std::string {
    const auto pointers = name + "_archetype const* __cpp2_trait, "
        "std::remove_cvref_t<__cpp2_T> const* __cpp2_type";
    auto satisfied = std::string{};
    auto members = associated_aliases(associated, "__cpp2_T");
    for (const auto& value : own) {
        if (value.bound.empty()) continue;
        const auto bound = bound_name(value) + "()";
        satisfied += (satisfied.empty() ? "" : " && ") + bound;
        members += "    " + bound_name(value) + ": () -> bool == " + value.bound +
            (value.archetype.empty() ? "" : "_implemented") + "<" + value.name + ">;\n";
    }
    for (const auto& function : functions) {
        auto parameters = std::string{"__cpp2_T"} + (function.is_inout ? "& " : " const& ") +
            "__cpp2_self";
        for (const auto& parameter : function.parameters) parameters += ", " + parameter.cpp1;
        const auto arguments = argument_list(function);
        const auto argument = function.return_combines ? "type (" + function.return_type + ")"
                                                       : function.return_type;
        const auto requirement = [&](const std::string& call) {
            return function.return_type.empty() ? call + ";"
                : function.returns_forward
                ? "{ (" + call + ")& } -> std::convertible_to<std::add_pointer_t<" +
                      forwarded_type(function, argument) + ">>;"
                : "{ " + call + " } -> std::convertible_to<" + argument + ">;";
        };
        const auto member = "__cpp2_self.." + function.name + "(" + arguments + ")";
        const auto index = std::to_string(function.index);
        const auto has = "__cpp2_has_" + index;
        satisfied += (satisfied.empty() ? "" : " && ") + has + "()";
        members += "    __cpp2_member_" + index + ": () -> bool == requires (" + parameters +
            ") { " + member + "; };\n"
            "    " + has + ": () -> bool == requires (" + parameters + ") { " +
            requirement(member) + " } || (!__cpp2_member_" + index + "() && requires (" + pointers +
            ", " + parameters + ") { " +
            requirement(implementation("__cpp2_trait", "__cpp2_type") + "::" + function.name +
                        "(__cpp2_self" + (arguments.empty() ? "" : ", " + arguments) + ")") +
            " });\n"
            "    " + calls_name(function) + ": " + self_signature(function) +
            " = { std::abort(); }\n";
        if (!function.is_provided) continue;
        members += "    " + default_name(function) + ": " + self_signature(function) +
            " = { std::abort(); }\n";
    }
    return name + "_calls: <__cpp2_T> type = {\n" + members +
        "    __cpp2_satisfied: () -> bool == " + (satisfied.empty() ? "true" : satisfied) +
        ";\n}\n";
}

// `Trait_functions`, a namespace of the functions the trait declares, each a
// template for the types implementing it, which a call `x.f()` calls where the
// trait is in scope.
auto render_functions(const std::string& name, const std::vector<trait_function>& functions)
    -> std::string {
    auto result = name + "_functions: namespace = {\n";
    for (const auto& function : functions) {
        const auto aliased = with_type_aliases(function, [](const associated_type& value) {
            return type_of(value, "__cpp2_T");
        });
        result += "    " + function.name + ": <__cpp2_T> " + self_signature(aliased) +
            " requires " + function.trait + "_implemented<__cpp2_T>" +
            body(aliased, call_of(function, "__cpp2_T", calls_name(function), "__cpp2_self"));
    }
    return result + "}\n";
}

// `Trait_defaults: <T> type`, whose members are the trait's functions, called
// on an object of type `T`, or const `T` for those taking `this`, and the
// bodies the trait provides, which find the trait's functions as members.
auto render_defaults(const std::string& name, const std::vector<trait_function>& functions,
                     const std::vector<associated_type>& associated) -> std::string {
    auto result = name + "_defaults: @struct <__cpp2_T> type = {\n" +
        associated_aliases(associated, "std::remove_const_t<__cpp2_T>") +
        "    __cpp2_object: cpp1_ref<__cpp2_T>;\n";
    for (const auto& function : functions) {
        result += "    " + function.name + ": " + signature(function, "", true) +
            body(function, call_of(function, "std::remove_const_t<__cpp2_T>",
                                   calls_name(function), "__cpp2_object"));
    }
    return result + "}\n";
}

// The Cpp1 body of `__cpp2_call_i`.
auto call_body(const std::string& name, const trait_function& function) -> std::string {
    const auto arguments = cpp1_arguments(function);
    const auto called = cpp1_identifier(function.name) + "(";
    const auto statement = [&](const std::string& call) {
        return function.return_type.empty() ? "static_cast<void>(" + call + ");"
                                            : "return " + call + ";";
    };
    const auto has = "__cpp2_has_" + std::to_string(function.index) + "()";
    return "{ if constexpr (!" + has + ") { static_assert(" + has +
        ", \"this type does not have the function '" + function.name + "' of the trait '" + name +
        "'\"); } else if constexpr (__cpp2_member_" + std::to_string(function.index) + "()) { " +
        statement("__cpp2_self." + called + arguments + ")") + " } else { " +
        statement(implementation("std::declval<" + cpp1_identifier(name) + "_archetype const*>()",
                                 "std::declval<std::remove_cvref_t<__cpp2_T> const*>()") +
                  "::" + called + "__cpp2_self" + (arguments.empty() ? "" : ", " + arguments) + ")") +
        " } }";
}

// The Cpp1 body of `__cpp2_default_i`, which calls the function of that name
// of `Trait_defaults`, an lvalue as its `inout this` functions require.
auto default_body(const std::string& name, const trait_function& function) -> std::string {
    return "{ auto __cpp2_defaults = " + cpp1_identifier(name) + "_defaults<__cpp2_T" +
        (function.is_inout ? "" : " const") + ">{__cpp2_self}; return __cpp2_defaults." +
        default_name(function) + "(" + cpp1_arguments(function) + "); }";
}

// Whether an archetype satisfies the bound of each of `associated`.
auto has_archetypes(const std::vector<associated_type>& associated) -> bool {
    return std::ranges::all_of(associated, [](const associated_type& value) {
        return value.bound.empty() || !value.archetype.empty();
    });
}

// `Trait_archetype`: a type with exactly the trait's functions, which may be
// instantiated against but never called. A function the trait provides calls
// its body, which is so checked against the trait's functions. An associated
// type is a type without members, or the archetype of the trait that bounds it.
// No body is checked where a concept bounds one, which that type does not satisfy.
auto render_archetype(const std::string& name, const std::vector<trait_function>& functions,
                      const std::vector<associated_type>& associated) -> std::string {
    auto result = name + "_archetype: @cpp1_rule_of_zero type = {\n";
    for (const auto& value : associated) {
        result += "    " + value.name + (value.archetype.empty()
            ? ": @cpp1_rule_of_zero type = { }\n" : ": type == " + value.archetype + ";\n");
    }
    const auto checked = has_archetypes(associated);
    for (const auto& function : functions) {
        const auto calls = checked && function.is_provided;
        result += "    " + function.name + ": " + signature(function, "", calls) +
            (calls
                 ? body(function, call_of(function, name + "_archetype", default_name(function),
                                          "this"))
                 : " = { std::abort(); }\n");
    }
    return result + "}\n";
}

// `dyn_Trait`: a value holding any copyable type satisfying the trait, through
// the inner `@interface` `__cpp2_interface` and its implementation
// `__cpp2_model<__cpp2_T>`, which holds the value. It is a template for the
// trait's associated types.
auto render_dyn(const std::string& name, const std::vector<trait_function>& functions,
                const std::vector<associated_type>& associated) -> std::string {
    const auto dyn = "dyn_" + name;
    const auto [parameters, aliases] = associated_parameters(associated);
    auto same_types = std::string{};
    for (const auto& value : associated) {
        same_types += " && std::same_as<" + type_of(value, "__cpp2_T") + ", " + value.name + ">";
    }
    auto interface = std::string{};
    auto model = std::string{};
    auto forwarders = std::string{};
    for (const auto& function : functions) {
        interface += "        " + function.name + ": " + signature(function, "", true) + ";\n";
        model += "        " + function.name + ": " + signature(function, "override ", true) +
            body(function, call_of(function, "__cpp2_T", calls_name(function), "__cpp2_value"));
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
        "    __cpp2_model: <__cpp2_T: " + name + "> type = {\n"
        "        this: __cpp2_interface = ();\n"
        "        __cpp2_value: __cpp2_T;\n"
        "        operator=: (out this, copy value: __cpp2_T) = { __cpp2_value = value; }\n"
        "        __cpp2_clone: (override this) -> std::unique_ptr<__cpp2_interface> = "
        "std::make_unique<__cpp2_model>(__cpp2_value);\n" + model +
        "    }\n"
        "    __cpp2_self: std::unique_ptr<__cpp2_interface>;\n"
        "    operator=: <__cpp2_T: " + name + "> (implicit out this, copy value: __cpp2_T) "
        "requires !std::same_as<__cpp2_T, " + dyn + "> && std::copy_constructible<__cpp2_T>" + same_types + " = { "
        "__cpp2_self = std::make_unique<__cpp2_model<__cpp2_T>>(value); }\n"
        "    operator=: (out this, that) = { __cpp2_self = that.__cpp2_self*.__cpp2_clone(); }\n"
        "    operator=: (out this, move that) = { __cpp2_self = that.__cpp2_self; }\n"
        "    operator=: (inout this, that) = { __cpp2_self = that.__cpp2_self*.__cpp2_clone(); }\n"
        "    operator=: (inout this, move that) = { __cpp2_self = that.__cpp2_self; }\n" +
        forwarders + "}\n";
}

// Adds to `type` the declaration `__cpp2_implements`, found by argument-dependent
// lookup from the archetype of each of `traits` and `type`, which says that
// `type`, and so a type derived from it, implements them.
auto add_implementations(ir_program& program, ir_declaration& type,
                         const std::vector<std::string>& traits) -> void {
    auto member = ir_declaration{};
    member.kind = declaration_kind::function;
    member.name = std::string{generated_name_prefix} + "implements";
    member.scope = declaration_scope::type_scope;
    member.access = access_kind::public_access;
    member.span = type.span;
    member.is_generated = true;
    member.is_type_member = true;
    for (const auto& trait : traits) {
        member.cpp1_text += (member.cpp1_text.empty() ? "" : " ") + std::string{"[[maybe_unused]] friend auto "} +
            member.name + "(" + trait + "_archetype const*, " + cpp1_identifier(type.name) +
            " const*) -> std::type_identity<" + cpp1_identifier(type.name) + "> { return {}; }";
    }
    member.symbol = add_symbol(program, {invalid_symbol, member.name, member.kind, type.symbol, 0,
                                         member.type, member.span, true});
    type.members.push_back(std::move(member));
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
        add_error(diagnostics, origin.span, "trait-generated-code",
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
    if (found == named.end()) return nullptr;
    const auto trait = traits.find(found->second);
    return trait == traits.end() ? nullptr : &trait->second;
}

// The arguments of the `index`th metafunction of `type`, as written.
static auto arguments_at(const ir_declaration& type, std::size_t index) -> std::vector<std::string> {
    return index < type.metaclass_arguments.size() ? type.metaclass_arguments[index]
                                                   : std::vector<std::string>{};
}

auto collect_traits(const ir_program& program) -> trait_table {
    auto result = trait_table{};
    auto needs_scopes = false;
    const auto add = [&](const ir_declaration& declaration) -> trait_info& {
        auto& info = result.traits[declaration.symbol];
        info.name = declaration.name;
        info.qualified_name = qualified_name(program, declaration.symbol);
        return info;
    };
    auto declared = std::vector<const ir_declaration*>{};
    ir_detail::visit_declarations(program.declarations, [&](const ir_declaration& declaration) {
        if (declaration.kind != declaration_kind::type) return;
        needs_scopes = needs_scopes || has_metaclass(declaration, "impl");
        if (!has_metaclass(declaration, "trait")) return;
        auto& info = add(declaration);
        // `apply_trait` reports the errors.
        auto errors = std::vector<diagnostic>{};
        if (auto functions = declared_functions(declaration, info.qualified_name, errors)) {
            info.functions = std::move(*functions);
        }
        needs_scopes = needs_scopes || std::ranges::any_of(declaration.members, [](const auto& member) {
            return is_required_trait(member) || is_associated_type(member);
        });
        declared.push_back(&declaration);
    });
    // An included header's traits have become concepts.
    ir_detail::visit_declarations(program.included, [&](const ir_declaration& declaration) {
        if (declaration.kind == declaration_kind::concept_declaration &&
            has_metaclass(declaration, "trait")) {
            auto& info = add(declaration);
            info.functions = declaration.trait_functions;
            info.associated = declaration.associated_types;
            info.required = declaration.required_traits;
        }
    });
    if (!needs_scopes) return result;
    const auto scopes = scope_model{program};
    const auto lookup = [&](std::string_view name, scope_point point) {
        const auto* entry = scopes.lookup(name, point);
        return entry == nullptr ? nullptr : scopes.resolve(*entry);
    };
    // Each trait after those it requires, whose functions it has.
    auto complete = std::set<symbol_id>{};
    const auto complete_trait = [&](const auto& self, const ir_declaration& declaration,
                                    std::vector<symbol_id> requiring) -> void {
        if (!complete.insert(declaration.symbol).second) return;
        requiring.push_back(declaration.symbol);
        auto& info = result.traits[declaration.symbol];
        auto functions = std::vector<trait_function>{};
        for (const auto& member : declaration.members) {
            if (!is_required_trait(member)) continue;
            const auto* entry = lookup(member.type.text, scopes.outside(declaration.symbol));
            const auto found = entry == nullptr ? result.traits.end()
                                                : result.traits.find(entry->symbol);
            if (found == result.traits.end() ||
                std::ranges::find(requiring, entry->symbol) != requiring.end()) {
                info.invalid_requirements.push_back(member.symbol);
                continue;
            }
            for (const auto* other : declared) {
                if (other->symbol == entry->symbol) self(self, *other, requiring);
            }
            auto names = found->second.required;
            names.push_back(found->second.qualified_name);
            for (const auto& value : found->second.associated) {
                if (std::ranges::find(info.associated, value.alias, &associated_type::alias) == info.associated.end()) {
                    info.associated.push_back(value);
                }
            }
            for (const auto& name : names) {
                if (std::ranges::find(info.required, name) != info.required.end()) continue;
                info.required.push_back(name);
                for (const auto& function : found->second.functions) {
                    if (function.trait == name) functions.push_back(with_type_aliases(function, declared_name));
                }
            }
        }
        for (const auto& member : declaration.members) {
            if (!is_associated_type(member)) continue;
            auto value = associated_type{member.name, {}, {}, info.qualified_name + "_" + member.name};
            if (!member.is_associated_type) {
                const auto* entry = lookup(member.type.text, scopes.outside(declaration.symbol));
                const auto bound = entry == nullptr ? result.traits.end()
                                                    : result.traits.find(entry->symbol);
                if (bound != result.traits.end()) {
                    value.bound = bound->second.qualified_name;
                    value.archetype = value.bound + "_archetype";
                }
                else if (entry == nullptr || entry->kind == scope_model::entry_kind::concept_declaration) {
                    value.bound = member.type.text;
                }
                else info.invalid_requirements.push_back(member.symbol);
            }
            info.associated.push_back(std::move(value));
        }
        for (auto& function : info.functions) function.associated = info.associated;
        std::ranges::move(info.functions, std::back_inserter(functions));
        info.functions = std::move(functions);
    };
    for (const auto* declaration : declared) complete_trait(complete_trait, *declaration, {});
    // The traits implemented for each type, by its symbol or its text.
    auto implemented = std::set<std::pair<symbol_id, std::string>>{};
    ir_detail::visit_declarations(program.declarations, [&](const ir_declaration& declaration) {
        if (declaration.kind != declaration_kind::type) return;
        for (auto index = std::size_t{0}; index < declaration.metaclasses.size(); ++index) {
            const auto arguments = arguments_at(declaration, index);
            if (declaration.metaclasses[index] != "impl" || arguments.empty()) continue;
            const auto key = std::pair{declaration.symbol, index};
            const auto outside = scopes.outside(declaration.symbol);
            const auto* entry = lookup(unescaped_names(arguments.front()), outside);
            if (entry == nullptr) result.undeclared.insert(key);
            if (entry == nullptr || !result.traits.contains(entry->symbol)) continue;
            result.named[key] = entry->symbol;
            auto type = std::to_string(declaration.symbol);
            if (arguments.size() > 1) {
                const auto* named = lookup(unescaped_names(arguments[1]), outside);
                type = named != nullptr ? std::to_string(named->symbol)
                                        : render_cpp1_type(parse_type(arguments[1]), nullptr);
            }
            if (!implemented.emplace(entry->symbol, type).second) result.repeated.insert(key);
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
    if (!declared_functions(type, info.qualified_name, diagnostics)) return {};
    auto failed = false;
    for (const auto& member : type.members) {
        if (std::ranges::find(info.invalid_requirements, member.symbol) ==
            info.invalid_requirements.end()) {
            continue;
        }
        add_error(diagnostics, member.span, "trait-requirement", "'" + member.type.text +
                  (is_required_trait(member)
                       ? "' is not a trait that '" + type.name + "' can require"
                       : "' is not a trait or concept that can bound the associated type '" +
                             member.name + "'"));
        failed = true;
    }
    const auto& functions = info.functions;
    for (auto function = functions.begin(); function != functions.end(); ++function) {
        const auto other = std::find_if(functions.begin(), function, [&](const auto& value) {
            return value.name == function->name && value.trait != function->trait;
        });
        if (other == function) continue;
        add_error(diagnostics, type.span, "trait-function-conflict",
                  "the trait '" + type.name + "' has a function '" + function->name + "' from '" +
                  other->trait.substr(2) + "' and another from '" + function->trait.substr(2) + "'");
        failed = true;
    }
    const auto& associated = info.associated;
    for (auto value = associated.begin(); value != associated.end(); ++value) {
        const auto other = std::find_if(associated.begin(), value,
            [&](const associated_type& earlier) { return earlier.name == value->name; });
        if (other == value) continue;
        const auto trait_of = [](const associated_type& named) {
            return named.alias.substr(2, named.alias.size() - named.name.size() - 3);
        };
        add_error(diagnostics, type.span, "trait-type-conflict",
                  "the trait '" + type.name + "' has an associated type '" + value->name + "' from '" +
                  trait_of(*other) + "' and another from '" + trait_of(*value) + "'");
        failed = true;
    }
    // The declarations of the trait's scope, also in another block of a
    // reopened namespace.
    const auto scope = scope_name(program, type.symbol);
    auto own_types = associated;
    std::erase_if(own_types, [&](const associated_type& value) {
        return value.alias != info.qualified_name + "_" + value.name;
    });
    auto names = std::vector{type.name + "_implemented", type.name + "_types", type.name + "_calls",
                             type.name + "_functions", type.name + "_defaults",
                             type.name + "_archetype", "dyn_" + type.name};
    for (const auto& value : own_types) {
        names.push_back(type.name + "_" + value.name);
        if (std::ranges::count(names, names.back()) == 1) continue;
        add_error(diagnostics, type.span, "trait-generated-name", "the trait '" + type.name +
                  "' declares '" + names.back() + "'; rename its associated type '" + value.name + "'");
        failed = true;
    }
    ir_detail::visit_declarations(program.declarations, [&](const ir_declaration& declaration) {
        const auto name = std::ranges::find(names, declaration.name);
        if (name == names.end() || declaration.is_generated ||
            scope_name(program, declaration.symbol) != scope) {
            return;
        }
        add_error(diagnostics, declaration.span, "trait-generated-name",
                  "the trait '" + type.name + "' declares '" + *name + "'; rename this declaration");
        failed = true;
    });
    if (failed) return {};
    const auto own = own_functions(functions, info.qualified_name);
    const auto has_defaults = std::ranges::any_of(own, &trait_function::is_provided);
    auto before = parse_declarations(
        render_implementation(type.name, own_types) + render_types(type.name, own, associated) +
            render_calls(type.name, own, associated, own_types) +
            (has_defaults ? render_defaults(type.name, functions, associated) : std::string{}),
        parent, type, program, experiments, diagnostics);
    auto condition = type.name + "_implemented<__cpp2_T>";
    for (const auto& name : info.required) condition += " && " + name + "<__cpp2_T>";
    auto concept_declaration = parse_declarations(
        type.name + ": <__cpp2_T> concept = " + condition + " && " + type.name +
            "_calls<__cpp2_T>::__cpp2_satisfied();",
        parent, type, program, experiments, diagnostics);
    auto after = parse_declarations(
        render_archetype(type.name, functions, associated) +
            render_dyn(type.name, functions, associated) +
            render_functions(type.name, own),
        parent, type, program, experiments, diagnostics);
    // `Trait_calls` follows the others.
    const auto calls_index = own_types.size() + 2;
    if (before.size() != calls_index + (has_defaults ? 2 : 1) || concept_declaration.size() != 1 ||
        after.size() != 3) {
        return {};
    }
    auto implemented = info.required;
    implemented.push_back(info.qualified_name);
    for (auto& declaration : after) {
        if (declaration.kind == declaration_kind::type) {
            add_implementations(program, declaration, implemented);
        }
    }
    for (const auto& function : own) {
        for (auto& member : before[calls_index].members) {
            const auto calls = member.name == calls_name(function);
            if (!calls && member.name != default_name(function)) continue;
            member.cpp1_body = calls ? call_body(type.name, function)
                                     : default_body(type.name, function);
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
        if (member.is_generated || member.kind != declaration_kind::function) continue;
        const auto& function = own[index++];
        if (!function.is_provided) continue;
        auto& defaults = before.back();
        member.name = default_name(function);
        member.this_object = "__cpp2_object";
        program.symbols[member.symbol - 1].name = member.name;
        program.symbols[member.symbol - 1].parent = defaults.symbol;
        defaults.members.push_back(std::move(member));
    }
    // The trait becomes the concept, keeping its symbol.
    auto& generated = concept_declaration.front();
    for (auto& symbol : program.symbols) {
        if (symbol.parent == generated.symbol) symbol.parent = type.symbol;
        if (symbol.id == generated.symbol) symbol.name.clear();
    }
    program.symbols[type.symbol - 1].kind = declaration_kind::concept_declaration;
    type.kind = declaration_kind::concept_declaration;
    type.trait_functions = functions;
    type.required_traits = info.required;
    type.associated_types = associated;
    type.template_parameters = std::move(generated.template_parameters);
    type.body = std::move(generated.body);
    type.members.clear();
    return {std::move(before), std::move(after)};
}

// Checks the functions of `type`, an `@impl` of a trait for `instance`, and
// returns a `static_assert` for each whose first parameter's type is spelled
// otherwise, which compares the types, as the compiler sees through aliases.
static auto check_functions(const ir_declaration& type, const std::string& instance,
                            const std::vector<associated_type>& associated,
                            const experiment_set& experiments, std::vector<diagnostic>& diagnostics)
    -> std::optional<std::string> {
    const auto instance_type = render_cpp1_type(
        parse_type(instance, {}, {experiments.enabled("type-operators")}), nullptr);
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
            std::ranges::find(associated, member.name, &associated_type::name) != associated.end())) {
            continue;
        }
        if (member.kind != declaration_kind::function) {
            error(member, "impl-member-kind", "an '@impl<Trait, Type>' may only declare functions "
                  "and the associated types of the trait");
        }
        else if (receiver(member) != nullptr) {
            error(member, "impl-this", "a function of an '@impl<Trait, Type>' takes the instance "
                  "as its first parameter, as in '(x: " + instance + ")', not 'this'");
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

// The functions that `functions` provides and no function of `type` replaces.
static auto inherited_functions(const std::vector<trait_function>& functions,
                                const ir_declaration& type) -> std::vector<trait_function> {
    auto result = std::vector<trait_function>{};
    for (const auto& function : functions) {
        if (function.is_provided &&
            std::ranges::none_of(type.members, [&](const ir_declaration& member) {
                return member.name == function.name;
            })) {
            result.push_back(with_type_aliases(function, declared_name));
        }
    }
    return result;
}

auto apply_impl(ir_program& program, ir_declaration& type, const ir_declaration* parent,
                std::size_t index, bool in_template, const trait_table& traits,
                const experiment_set& experiments, std::vector<diagnostic>& diagnostics)
    -> std::optional<surrounding_declarations> {
    const auto arguments = arguments_at(type, index);
    const auto error = [&](std::string code, std::string message) {
        add_error(diagnostics, type.span, std::move(code), std::move(message));
    };
    if (arguments.empty() || arguments.size() > 2) {
        error("impl-arguments", "'@impl' takes a trait, as in '@impl<Shape>', or a trait and "
              "the type that implements it, as in '@impl<Shape, Circle>'");
        return std::nullopt;
    }
    const auto is_external = arguments.size() == 2;
    // An external implementation, which gets no other generated members.
    const auto failed = is_external ? std::optional{surrounding_declarations{}} : std::nullopt;
    const auto* trait = traits.named_by(type, index);
    // A trait this translation unit does not declare is checked as a concept.
    if (trait == nullptr && !traits.undeclared.contains({type.symbol, index})) {
        error("impl-not-trait", "'" + unescaped_names(arguments[0]) +
              "' does not name a trait declared in this translation unit");
        return failed;
    }
    const auto is_template = in_template || !type.template_parameters.empty();
    if (is_template && (is_external || trait == nullptr)) {
        error("impl-template-type", is_external
            ? "an '@impl<Trait, Type>' cannot be a template or in one"
            : "a template type, or a type in a template, cannot be checked against a concept");
        return failed;
    }
    if (is_external && type.metaclasses.size() != 1) {
        error("impl-arguments", "a type declared with '@impl<Trait, Type>' implements one trait, "
              "and takes no other metafunction");
        return failed;
    }
    if (is_external && parent != nullptr && parent->kind != declaration_kind::namespace_node) {
        error("impl-scope", "an '@impl<Trait, Type>' must be declared at namespace scope");
        return failed;
    }
    const auto instance = is_external ? unescaped_names(arguments[1]) : type.name;
    if (traits.repeated.contains({type.symbol, index})) {
        error("impl-repeated", "'" + trait->name + "' is already implemented for '" + instance + "'");
        return failed;
    }
    if (is_external) {
        auto parsed = parse_generated_members("__cpp2_type: type == " + arguments[1] + ";", type,
                                              program, type.span, experiments);
        if (!parsed.error.empty()) {
            error("impl-arguments", "'" + instance + "' is not a type: " + parsed.error);
            return failed;
        }
        const auto same_types = check_functions(type, instance,
            trait == nullptr ? std::vector<associated_type>{} : trait->associated, experiments, diagnostics);
        if (!same_types) return failed;
        type.trailing_cpp1 += *same_types;
        std::ranges::move(parsed.members, std::back_inserter(type.members));
    }
    for (const auto& value : trait == nullptr ? std::vector<associated_type>{} : trait->associated) {
        if (std::ranges::any_of(type.members, [&](const ir_declaration& member) {
                return member.kind == declaration_kind::type && member.name == value.name;
            })) {
            continue;
        }
        error("impl-associated-type", "'" + trait->name + "' has the associated type '" + value.name +
              "'; declare it in '" + type.name + "', as in '" + value.name + ": type == int;'");
        return failed;
    }
    // The checks of the implementation.
    const auto checked = qualified_name(program, type.symbol) + (is_external ? "::__cpp2_type" : "");
    const auto check = [&](const std::string& condition, const std::string& message) {
        if (is_template) return;
        type.trailing_cpp1 += (type.trailing_cpp1.empty() ? "" : "\n") +
            std::string{"static_assert("} + condition + ", \"" + message + "\");";
    };
    if (trait == nullptr) {
        check(render_cpp1_type(parse_type(arguments.front()), nullptr) + "<" + checked + ">",
              instance + " does not satisfy " + unescaped_names(arguments[0]));
    }
    // A function that two of its traits have must be the type's own.
    for (auto earlier = std::size_t{0}; trait != nullptr && !is_external && earlier < index; ++earlier) {
        const auto* other = traits.named_by(type, earlier);
        if (other == nullptr) continue;
        for (const auto& function : own_functions(trait->functions, trait->qualified_name)) {
            const auto same = std::ranges::find_if(other->functions, [&](const trait_function& value) {
                return value.name == function.name && value.trait == other->qualified_name;
            });
            if (same == other->functions.end() ||
                !(same->is_provided || function.is_provided) ||
                std::ranges::any_of(type.members, [&](const ir_declaration& member) {
                    return !member.is_generated && member.name == function.name;
                })) {
                continue;
            }
            error("impl-function-conflict", "'" + instance + "' implements both '" + other->name +
                  "' and '" + trait->name + "', which have a function '" + function.name +
                  "'; declare the one to use in '" + instance + "'");
            return std::nullopt;
        }
    }
    auto generated = std::string{};
    if (trait != nullptr) {
        const auto calls = trait->qualified_name + "_calls<" + checked + ">::";
        const auto own = own_functions(trait->functions, trait->qualified_name);
        if (is_external) {
            check(trait->qualified_name + "_implemented<" + checked + ">", "an implementation of '" + trait->name +
                  "' for '" + instance + "' must be declared in the namespace of the trait or "
                  "of the type");
        }
        for (const auto& name : trait->required) {
            check(name + "<" + checked + ">", "'" + instance + "' implements '" + trait->name +
                  "', so it must also implement '" + name.substr(2) + "'");
        }
        for (const auto& value : trait->associated) {
            if (value.bound.empty() || value.alias != trait->qualified_name + "_" + value.name) continue;
            check(calls + bound_name(value) + "()", "the associated type '" + value.name + "' of '" + instance +
                  "' does not satisfy '" + unescaped_names(value.bound.starts_with("::") ? value.bound.substr(2) : value.bound) +
                  "', as the trait '" + trait->name + "' requires");
        }
        for (const auto& function : own) {
            check(calls + "__cpp2_has_" + std::to_string(function.index) + "()", "'" + instance +
                  "' does not have the function '" + function.name + "' of the trait '" +
                  trait->name + "'");
        }
        for (const auto& member : type.members) {
            const auto function = std::ranges::find(own, member.name, &trait_function::name);
            if (!is_external || member.is_generated || function == own.end()) continue;
            check("!" + calls + "__cpp2_member_" + std::to_string(function->index) + "()", "'" +
                  instance + "' has a member '" + function->name + "', which is called instead of "
                  "the function '" + function->name + "' of this implementation");
        }
        for (const auto& function : inherited_functions(own, type)) {
            for (const auto& base : type.members) {
                // `Trait_calls` of a base that implements no trait has no associated types.
                if (is_external || !trait->associated.empty() || base.name != "this" || base.is_generated) continue;
                const auto base_type = "<" + render_cpp1_type(base.type, nullptr) + ">";
                check(trait->qualified_name + "_implemented" + base_type + " || !" +
                      trait->qualified_name + "_calls" + base_type + "::__cpp2_member_" +
                      std::to_string(function.index) + "()", "'" + instance + "' has a function '" +
                      function.name + "' from '" + base.type.text + "' and another from the trait '" +
                      trait->name + "'; declare the one to use");
            }
            const auto call = [&](const std::string& object) {
                return body(function, call_of(function, is_external ? arguments[1] : type.name,
                                              default_name(function), object));
            };
            generated += function.name + ": " + (is_external
                ? "(" + std::string{function.is_inout ? "inout" : "in_ref"} + " __cpp2_self: " +
                      arguments[1] + parameter_list(function, true) + ")" + return_list(function) +
                      call("__cpp2_self")
                : signature(function, "", true) + call("this"));
        }
        if (!is_external) add_implementations(program, type, {trait->qualified_name});
    }
    auto parsed = parse_generated_members(generated, type, program, type.span, experiments);
    if (!parsed.error.empty()) {
        error("trait-generated-code", internal_error_message(
            "'@impl' generated code that is not valid Cpp2 (" + parsed.error + ")") + ":\n" +
            generated);
        return failed;
    }
    std::ranges::move(parsed.members, std::back_inserter(type.members));
    if (!is_external || trait == nullptr) return failed;
    auto after = parse_declarations(
        "__cpp2_implements: (_: *const " + trait->qualified_name + "_archetype, _: *const " +
            type.name + "::__cpp2_type) -> std::type_identity<" + type.name + "> = ();",
        parent, type, program, experiments, diagnostics);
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
        const auto* entry = scopes.lookup(type.text, point);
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
        const auto* trait = type.components.empty() || !type.components.back().has_arguments
            ? trait_at(type, point) : nullptr;
        if (trait != nullptr) {
            diagnostics.push_back({"trait-as-type", diagnostic_severity::error, span,
                                   "'" + type.text + "' is a trait, not a type; use 'dyn_" +
                                   trait->name + "' for a value of any type satisfying it, or "
                                   "constrain a template parameter with it"});
            return;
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
        if (trait != nullptr && scopes.associated_types(type, point).empty()) {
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
        for (const auto& parameter : function.template_parameters) {
            const auto* trait = parameter.is_variadic ? nullptr : trait_at(parameter.type, point);
            if (trait == nullptr || !has_archetypes(trait->associated)) return {};
            const auto separator = result.first.empty() ? "" : ", ";
            result.first += separator + trait->qualified_name + "_archetype";
            result.second += separator + trait->name + "_archetype";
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
                const auto at = declaration.alias_begin
                    ? source_span{*declaration.alias_begin, declaration.span.end}
                    : declaration.span;
                check(parse_type(declaration.alias, at), at, scopes.outside(declaration.symbol));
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

}
