#include "distinct_types.hpp"

#include "../generated_members.hpp"
#include "../cpp1_type_renderer.hpp"
#include "../ir_walk.hpp"
#include "../metafunction_names.hpp"
#include "enums.hpp"
#include "generated_text.hpp"
#include "special_members.hpp"

#include <algorithm>
#include <charconv>
#include <ranges>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace cppfrontier::reflection_detail {

namespace {

// The underlying type of a `@newtype<U>`, `@quantity<U>` or `@unit<U, ...>`
// declaration, or empty with a diagnostic.
auto underlying_type_of(const ir_declaration& declaration, std::string_view metaclass,
                        std::vector<diagnostic>& diagnostics) -> std::string {
    const auto& arguments = metafunction_use_of(declaration, metaclass)->arguments;
    auto argument = arguments.empty() ? std::string{} : arguments.front().text;
    if (argument.empty()) {
        diagnostics.push_back({
            "newtype-without-underlying-type", diagnostic_severity::error, declaration.span,
            "'@" + std::string{metaclass} + "' needs the underlying type as its argument, as in '@" +
                std::string{metaclass} + "<i64>'"});
    }
    return argument;
}

auto is_distinct_type_metafunction(std::string_view name) -> bool {
    return name == metafunction_name::newtype || name == metafunction_name::quantity || name == metafunction_name::unit;
}

// `@newtype`, `@quantity` and `@unit` generate the whole type, so they combine
// only with `@hashable` and `@delegate`, which add functions over its members
// and so follow it, and `@print`; a `@unit` type, an alias, with `@print` only.
// The first of them reports each other metafunction; false for each of them then.
auto check_distinct_type_composition(metafunction_context& context) -> bool {
    const auto& uses = context.type.metafunctions;
    const auto first = static_cast<std::size_t>(
        std::ranges::find_if(uses, is_distinct_type_metafunction, &metafunction_use::name) - uses.begin());
    const auto is_unit = uses[first].name == metafunction_name::unit;
    auto valid = true;
    for (auto index = std::size_t{0}; index < uses.size(); ++index) {
        const auto& other = uses[index].name;
        const auto uses_members = !is_unit && (other == metafunction_name::hashable || other == metafunction_name::delegate);
        if (index == first || other == metafunction_name::print || (uses_members && index > first)) continue;
        valid = false;
        if (context.index != first) continue;
        context.state.diagnostics.push_back({
            "newtype-composition", diagnostic_severity::error, context.type.span,
            uses_members
                ? "'@" + other + "' must follow '@" + uses[first].name +
                      "', which generates the member it uses"
                : "'@" + other + "' cannot be combined with '@" + uses[first].name + "', which " +
                      (is_unit ? "makes the type an alias; only @print can"
                               : "generates the type's members; only @hashable, @delegate and "
                                 "@print can")});
    }
    return valid;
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

}

auto precedes_distinct_type(const metafunction_context& context) -> bool {
    return std::ranges::any_of(context.type.metafunctions | std::views::drop(context.index + 1),
                               is_distinct_type_metafunction, &metafunction_use::name);
}

auto apply_newtype(metafunction_context& context) -> void {
    auto& declaration = context.type;
    auto& diagnostics = context.state.diagnostics;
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
    probe.symbols = context.state.program.symbols;
    if (const auto failed = parse_generated_members(
            "value: " + underlying + ";\ncpp2_newtype_rep: type == " + underlying +
                ";\noperator=: (out this, v: " + underlying + ") = { }",
            declaration, probe, declaration.span, context.state.experiments).error;
        !failed.empty()) {
        diagnostics.push_back({"newtype-underlying-type", diagnostic_severity::error,
                               context.argument_span(),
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
    const auto is_quantity = metaclass == metafunction_name::quantity;
    // The types `declaration` is nested in, outermost first.
    auto enclosing = std::vector<const ir_declaration*>{};
    if (is_quantity) {
        find_enclosing(context.state.program.declarations, declaration, enclosing);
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
    add_generated_members(context.state.program, declaration, text, context.state.experiments, diagnostics);
    for (auto& member : declaration.members) {
        member.generates_no_assignment = member.is_generated && member.special_member ==
            ir_declaration::special_member_kind::converting_constructor;
    }
    // Cpp2 spells no conversion function. `t as U` is `cpp2::impl::as_<U>(t)`,
    // which converts a type that declares `cpp2_newtype_rep` by this one.
    const auto cpp1_underlying = render_cpp1_type(
        argument_type(underlying, declaration, context.state.program.grammar), nullptr);
    auto conversions = ir_declaration{};
    conversions.kind = declaration_kind::function;
    conversions.name = "operator " + underlying;
    conversions.scope = declaration_scope::type_scope;
    conversions.access = access_kind::public_access;
    conversions.span = declaration.span;
    conversions.is_generated = true;
    conversions.cpp1_text = "constexpr explicit operator " + cpp1_underlying +
        "() const { return value; }";
    add_member(context.state.program, declaration, std::move(conversions));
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
    scaled.body = parsed_expression{q + " * " + k, {}};
    auto following = surrounding_declarations{};
    following.after.push_back(std::move(scaled));
    context.state.surrounding.emplace_back(
        enclosing.empty() ? declaration.symbol : enclosing.front()->symbol, std::move(following));
}

auto apply_unit(metafunction_context& context) -> void {
    auto& declaration = context.type;
    auto& diagnostics = context.state.diagnostics;
    context.lower(member_generation::none);
    if (!check_distinct_type_composition(context)) return;
    const auto underlying = underlying_type_of(declaration, metafunction_name::unit, diagnostics);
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
    const auto& arguments = metafunction_use_of(declaration, metafunction_name::unit)->arguments;
    for (auto index = std::size_t{1}; index < arguments.size(); ++index) {
        // An integer literal, as an enumerator's value.
        const auto literal = integer_literal(arguments[index].text);
        auto value = 0;
        auto parsed = std::from_chars_result{};
        if (literal) {
            const auto& [digits, base] = *literal;
            parsed = std::from_chars(digits.data(), digits.data() + digits.size(), value, base);
            if (arguments[index].text.starts_with('-')) value = -value;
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
    declaration.alias = parsed_expression{
        "cpp2::quantity<" + underlying + ", cpp2::dims<" + dims + ">>", context.state.program.grammar};
    if (!declaration.template_parameters.empty()) return;
    const auto spelling = render_cpp1_type(parse_type(declaration.alias.source()), nullptr);
    const ir_declaration* same = nullptr;
    ir_detail::visit_declarations(context.state.program.declarations,
        [&](const ir_declaration& other) {
            if (same == nullptr && &other != &declaration && !other.alias.empty() &&
                other.template_parameters.empty() && has_metafunction(other, metafunction_name::unit) &&
                render_cpp1_type(parse_type(other.alias.source()), nullptr) == spelling) {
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

}
