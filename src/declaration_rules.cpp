#include "declaration_rules.hpp"

#include "diagnostic_codes.hpp"
#include "ir_walk.hpp"
#include "expression_queries.hpp"
#include "mentions.hpp"
#include "name_spelling.hpp"

#include <algorithm>
#include <iterator>
#include <string>

namespace cppfrontier {

namespace {

auto report(std::vector<diagnostic>& diagnostics, std::string code, source_span span, std::string message)
    -> void {
    diagnostics.push_back({std::move(code), diagnostic_severity::error, span, std::move(message)});
}

auto is_comparison(const ir_declaration& function) -> bool {
    return function.name == "operator==" || function.name == "operator<=>";
}

auto check_body(const ir_declaration& function, std::span<const symbol_id> declared,
                std::vector<diagnostic>& diagnostics) -> void {
    if (!function.body.empty() || function.function_statements) return;
    // A function the source declares without a body is virtual, or a
    // member defaultable as Cpp1's `= default`.
    if (std::ranges::binary_search(declared, function.symbol) &&
        (!is_comparison(function) || function.scope != declaration_scope::type_scope) &&
        (function.parameters.empty() ||
         (function.parameters.front().this_specifier != virtual_specifier::virtual_function &&
          function.parameters.front().this_specifier != virtual_specifier::override_function))) {
        report(diagnostics, "missing-function-body", function.span,
            "a function must have a body ('=' initializer), unless it is virtual (has a "
            "'virtual this' parameter) or is a defaultable member (operator== or operator<=>)");
    }
    // Contracts are checked in a body, so a pure virtual or defaulted
    // function would drop them.
    else if (!function.contracts.empty() && function.cpp1_body.empty()) {
        report(diagnostics, "contract-without-body", function.span,
            "a function without a body cannot have contracts, which are checked in its body");
    }
}

auto check_operator(const ir_declaration& function, std::vector<diagnostic>& diagnostics) -> void {
    // `++` and `--` update their operand in place (common.md), and the
    // postfix form is generated.
    if ((function.name == "operator++" || function.name == "operator--") &&
        (function.parameters.size() != 1 || function.parameters.front().passing != passing_style::inout)) {
        report(diagnostics, "increment-parameters", function.span,
            "an " + function.name + " must have a single 'inout' parameter; its postfix form is generated");
    }
    // `&&`, `||` and `,` would lose their sequencing and short-circuiting,
    // and unary `&` its built-in meaning.
    if (function.name == "operator&&" || function.name == "operator||" || function.name == "operator," ||
        (function.name == "operator&" && function.parameters.size() < 2)) {
        report(diagnostics, "operator-overload", function.span,
            "overloading '" + function.name + "' is not allowed");
    }
    if (is_comparison(function) && function.body.source() == "default") {
        report(diagnostics, "comparison-default", function.span,
            "Cpp2 has no '= default' - an '" + function.name + "' without a body is memberwise by default");
    }
}

auto check_virtual(const ir_declaration& function, std::vector<diagnostic>& diagnostics) -> void {
    if (function.parameters.empty() ||
        function.parameters.front().this_specifier == virtual_specifier::none) {
        return;
    }
    // Cpp1 does not allow a virtual function to deduce its return type,
    // also one declared `-> const _`, `-> *_` or `-> forward const _`.
    if (const auto form = return_form_of(function);
        form != return_form::implicit_void &&
        ((form != return_form::declared && form != return_form::declared_forwarding) ||
         function.type.core().is_wildcard())) {
        report(diagnostics, "virtual-deduced-return", function.span,
            "a virtual function cannot deduce its return type; declare it, as in "
            "'f: (virtual this) -> int = 1;'");
    }
    // Template parameters, a `forward` parameter, a parameter pack whose
    // type expands no enclosing class's pack, or a deduced parameter type
    // make a template, which Cpp1 does not allow to be virtual.
    if (!function.template_parameters.empty() ||
        std::any_of(std::next(function.parameters.begin()), function.parameters.end(),
            [&](const parameter& item) {
                return item.passing == passing_style::forward ||
                    (item.is_variadic &&
                     std::ranges::none_of(function.enclosing_packs, [&](const auto& name) {
                         return expands_name(item.type, name);
                     })) ||
                    (item.type.core().is_wildcard() && item.name != "that");
            })) {
        report(diagnostics, "virtual-template", function.span,
            "a virtual function cannot be a template, which template parameters, a "
            "'forward' parameter, a parameter pack or a deduced parameter type make it");
    }
    // Each class would declare its own result type, which Cpp1 rejects
    // as an invalid covariant return type.
    if (!function.named_returns.empty()) {
        report(diagnostics, "virtual-named-returns", function.span,
            "a virtual function cannot have named return values; declare a return type, as in "
            "'f: (virtual this) -> std::pair<int, int>'");
    }
}

// A deduced parameter's default function expression is a value of its
// closure type, made without the values a capture would hold.
auto check_default_arguments(const ir_program& program, const ir_declaration& function,
                             std::vector<diagnostic>& diagnostics) -> void {
    for (const auto& item : function.parameters) {
        const auto* expression = find_function_expression(program.function_expressions, closure_default(item));
        if (expression == nullptr || expression->captures.empty()) continue;
        report(diagnostics, "deduced-default-capture", item.name_span,
            "the function expression that is the default of deduced parameter '" + item.name +
                "' cannot capture, since its closure type is the parameter's type - name the object "
                "without '$', or declare the parameter's type, such as a 'std::function'");
    }
}

}

auto check_declared_names(const ir_program& program, std::vector<diagnostic>& diagnostics) -> void {
    const auto reserve = [&](const std::string& name, source_span span) {
        if (is_cpp2_support_name(name)) {
            report(diagnostics, "reserved-support-name", span, "'" + name + "' is a Cpp2 support name (cpp2::" + name +
                ") and cannot be declared");
        }
        // `cpp2_class` is the Cpp1 spelling of `__identifier__class`.
        if (auto escaped = std::string_view{name}; drop_prefix(escaped, escaped_cpp1_prefix) && is_escapable_cpp1_name(escaped)) {
            report(diagnostics, reserved_name_code, span,
                "'" + name + "' is the Cpp1 spelling of the name '" + std::string{escaped} +
                "' (" + escaped_name(escaped) + ") and cannot be declared");
        }
    };
    // The Cpp1 code names `cpp2::` and `std::`, which a namespace, type or type
    // template parameter of that name would hide; a namespace at file scope
    // reopens it.
    const auto reserve_namespace = [&](const std::string& name, source_span span) {
        if (name == "cpp2" || name == "std") {
            report(diagnostics, "reserved-namespace-name", span, "'" + name + "' names a namespace the translated code uses (" + name +
                "::), so it can be declared only as a namespace with a body at file scope, which reopens it");
        }
    };
    for (const auto& declared : program.symbols) {
        // `to_owned(x)` calls a member function `to_owned` of `x`.
        const auto customizes = declared.name == "to_owned" && declared.kind == declaration_kind::function &&
            declared.parent != invalid_symbol && program.symbols[declared.parent - 1].kind == declaration_kind::type;
        if (!customizes) reserve(declared.name, declared.span);
        if (declared.kind == declaration_kind::type ||
            (declared.kind == declaration_kind::namespace_node &&
             declared.parent != invalid_symbol)) {
            reserve_namespace(declared.name, declared.span);
        }
    }
    // A namespace alias at file scope does not reopen the namespace.
    for (const auto& declaration : program.declarations) {
        if (declaration.kind == declaration_kind::namespace_node && !declaration.alias.empty()) {
            reserve_namespace(declaration.name, declaration.span);
        }
    }
}

auto check_reflected_declarations(const ir_program& program, std::span<const symbol_id> declared,
                                  std::vector<diagnostic>& diagnostics) -> void {
    ir_detail::visit_declarations(program.declarations, [&](const ir_declaration& value) {
        if (value.kind != declaration_kind::function) return;
        check_body(value, declared, diagnostics);
        check_operator(value, diagnostics);
        check_virtual(value, diagnostics);
        check_default_arguments(program, value, diagnostics);
    });
}

}
