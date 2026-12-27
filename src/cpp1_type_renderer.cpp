#include "cpp1_type_renderer.hpp"
#include "cpp1_expression_renderer.hpp"
#include "declaration_bindings.hpp"
#include "expression_queries.hpp"
#include "lowering_context.hpp"
#include "lowering_detail.hpp"
#include "scope_model.hpp"
#include "source_nodes.hpp"

#include <cppfrontier/token.hpp>

#include <algorithm>
#include <cctype>
#include <ranges>
#include <vector>

namespace cppfrontier {
namespace {

// Marks where a declared name goes in a declarator.
constexpr auto placeholder = '@';

struct spelled_type final {
    std::string base;
    std::string declarator;
};

auto join(std::string base, const std::string& declarator) -> std::string {
    const auto word_character = [](char value) {
        return std::isalnum(static_cast<unsigned char>(value)) || value == '_' || value == '>' ||
            value == ')';
    };
    if (!base.empty() && !declarator.empty() &&
        word_character(base.back()) && word_character(declarator.front())) {
        base += ' ';
    }
    return base + declarator;
}

auto spelling(const spelled_type& type) -> std::string {
    auto declarator = type.declarator;
    std::erase(declarator, placeholder);
    return join(type.base, declarator);
}

auto named_spelling(const spelled_type& type, std::string_view name) -> std::string {
    auto declarator = type.declarator;
    const auto at = declarator.find(placeholder);
    if (at == std::string::npos) return type.base + " " + std::string{name};
    const auto pointer_declarator = at != 0 && declarator[at - 1] == '*' &&
        declarator.find('(') == std::string::npos;
    declarator.replace(at, 1, (pointer_declarator && !name.starts_with(' ') ? " " : "") +
                                  std::string{name});
    return join(type.base, declarator);
}

// How a type is spelled: `aliases` spells a fundamental alias `cpp2::u8`, as
// in an expression, instead of its Cpp1 type `unsigned char`, as in a
// declaration; `context` renders the expressions in it.
struct spelling_options final {
    bool aliases = false;
    const lowering_context* context = nullptr;
};

auto spell(const type_id& type, spelling_options options) -> spelled_type;

auto render(const type_id& type, spelling_options options) -> std::string;

auto alias_spelling(std::string_view name, bool aliases) -> std::string {
    if (aliases && is_fundamental_type_keyword(name)) return "cpp2::" + std::string{name};
    return std::string{cpp1_fundamental_spelling(name)};
}

// Text kept as written: names are spelled for Cpp1 and fundamental type
// keywords are mapped.
auto render_words(std::string_view text, bool aliases) -> std::string {
    const auto tokens = expression_tokens(text);
    auto result = std::string{};
    for (std::size_t index = 0; index < tokens.size(); ++index) {
        const auto& token = tokens[index];
        const auto previous = index > 0 ? std::string_view{tokens[index - 1].text} : "";
        const auto next = index + 1 < tokens.size() ? std::string_view{tokens[index + 1].text} : "";
        const auto blank = std::all_of(token.leading.begin(), token.leading.end(),
            [](char c) { return std::isspace(static_cast<unsigned char>(c)); });
        if (index > 0 && !(blank && (token.text == "::" || previous == "::"))) {
            result += token.leading;
        }
        if (token.kind != expression_token_kind::identifier) {
            result += token.text;
            continue;
        }
        const auto member = previous == "." || previous == "->";
        if (const auto fundamental = alias_spelling(token.text, aliases);
            !fundamental.empty() && previous != "::") {
            result += fundamental;
        }
        else if (token.text == "type_of" && previous != "::") {
            result += "CPP2_TYPEOF";
        }
        else if (is_cpp2_support_name(token.text) && !member && previous != "::" && next != "::") {
            result += "cpp2::" + token.text;
        }
        else {
            result += cpp1_identifier(token.text);
        }
    }
    return result;
}

// A value template argument, and `decltype(e)`, render as Cpp1 expressions.
auto render_argument(const type_id& argument, spelling_options options) -> std::string {
    if (argument.kind == type_kind::expression || argument.kind == type_kind::decltype_of) {
        return render_cpp1_type_expression(argument,
                                           type_expression_options(argument, options.context));
    }
    return render(argument, options);
}

// `typename` for a qualified name written `type T::x`, or a dependent
// qualified name; Cpp1 has no `typename int` or `typename T`, and a union
// is a `std::variant`.
auto needs_typename(const type_id& type) -> bool {
    if (type.is_operator()) return false;
    const auto qualified = type.kind == type_kind::name
        ? type.is_global || type.components.size() > 1
        : type.text.find("::") != std::string::npos;
    return (type.has_type_marker && qualified) ||
        ((type.kind == type_kind::name || type.kind == type_kind::cpp1) && type.is_dependent);
}

// A template argument of a dependent scope that lookup where it is written
// finds to be a type, as `traits<T>::value_type` of a Cpp2 type template.
auto names_dependent_type(const type_id& type, spelling_options options) -> bool {
    if (!type.dependent_scope || !type.written() || options.context == nullptr ||
        options.context->names == nullptr) {
        return false;
    }
    const auto& scopes = options.context->names->scopes();
    const auto point = scopes.at(type.span.begin);
    if (!point.valid()) return false;
    auto name = std::string{};
    for (const auto& component : type.components) {
        name += (name.empty() ? "" : "::") + component.identifier;
    }
    const auto* found = scopes.lookup(name, point);
    if (found != nullptr) found = scopes.resolve(*found);
    return found != nullptr && found->kind == scope_model::entry_kind::type;
}

// A call without arguments, `pt()`.
auto is_empty_call(const type_id& argument) -> bool {
    if (argument.kind != type_kind::expression) return false;
    const auto parsed = parse_expression_text(argument.text, {});
    const auto& root = parsed.root;
    const auto& call = root.kind == expression_kind::sequence && root.children.size() == 1
        ? root.children.front() : root;
    return call.kind == expression_kind::call && call.children.size() == 1 &&
        call.children.front().kind == expression_kind::name && call.first == 0 &&
        call.last == parsed.tokens.size();
}

// Where `identifier`, a name component of `type`, is written, from offset
// `from` of the type's text on, on the type's first line.
auto component_position(const type_id& type, std::string_view identifier, std::size_t& from)
    -> source_position {
    if (!type.written()) return {};
    const auto at = type.text.find(identifier, from);
    if (at == std::string::npos || type.text.find('\n') < at) return {};
    from = at + identifier.size();
    return {type.span.begin.line, type.span.begin.column + static_cast<std::uint32_t>(at)};
}

auto render_name(const type_id& type, spelling_options options) -> std::string {
    auto result = std::string{type.is_global ? "::" : ""};
    auto written = std::size_t{0};
    for (std::size_t index = 0; index < type.components.size(); ++index) {
        const auto& component = type.components[index];
        const auto at = component_position(type, component.identifier, written);
        if (index != 0) {
            result += "::";
            if (component.has_template_keyword) {
                result += "template ";
            }
        }
        const auto head = index == 0 && !type.is_global;
        if (head && (type.components.size() == 1 || component.has_arguments) &&
            is_cpp2_support_name(component.identifier)) {
            result += "cpp2::" +
                lowering_detail::tag_name(at, component.identifier, component.identifier);
        }
        else if (const auto fundamental = alias_spelling(component.identifier, options.aliases);
                 head && !fundamental.empty()) {
            result += lowering_detail::tag_name(at, component.identifier, std::string{fundamental});
        }
        else {
            result += lowering_detail::tag_name(at, component.identifier,
                                                cpp1_identifier(component.identifier));
        }
        if (!component.has_arguments) continue;
        result += '<';
        for (std::size_t argument = 0; argument < component.arguments.size(); ++argument) {
            if (argument != 0) result += ", ";
            const auto& value = component.arguments[argument];
            result += value.parenthesized ||
                    (index + 1 == type.components.size() && type.written() &&
                     parenthesizes_argument(type, argument, options.context))
                ? "(" + render_argument(value, options) + ")"
                : render_argument(value, options);
        }
        result += '>';
    }
    return result;
}

// `std::variant<A, B>` for `A | B`, without alternatives spelled alike in
// Cpp1; one remaining alternative is that type.
auto render_union(const type_id& type, spelling_options options) -> std::string {
    auto alternatives = std::vector<std::string>{};
    for (const auto& child : type.children) {
        auto spelled = render(child, options);
        if (std::find(alternatives.begin(), alternatives.end(), spelled) == alternatives.end()) {
            alternatives.push_back(std::move(spelled));
        }
    }
    if (alternatives.size() == 1) return alternatives.front();
    auto result = std::string{"std::variant<"};
    for (const auto& alternative : alternatives) {
        if (&alternative != &alternatives.front()) result += ", ";
        result += alternative;
    }
    return result + ">";
}

auto render_base(const type_id& type, spelling_options options) -> std::string {
    switch (type.kind) {
    case type_kind::none: return {};
    case type_kind::union_type: return render_union(type, options);
    // `C auto` for `_ is C`; Cpp1 has no `A & B auto`, so an operator
    // constraint is checked where the type is declared.
    case type_kind::deduced: {
        const auto* constraint = type.constraint();
        if (constraint == nullptr || constraint->is_operator()) return "auto";
        return render(*constraint, options) + " auto";
    }
    case type_kind::name: return render_name(type, options);
    case type_kind::fundamental: {
        const auto spelling = alias_spelling(type.text, options.aliases);
        return lowering_detail::tag_name(type.written() ? type.span.begin : source_position{},
                                         type.text, spelling.empty() ? type.text : spelling);
    }
    case type_kind::reference:
        return render(type.children.front(), options) + (type.is_rvalue ? "&&" : "&");
    case type_kind::pack: return render(type.children.front(), options) + "...";
    case type_kind::expression:
    case type_kind::decltype_of: return render_argument(type, options);
    default: return render_words(type.text, options.aliases);
    }
}

// `in`, `copy`, ... parameters of a function type, as in a declaration. An
// unnamed one is only its type: Clang rejects an attribute in a function type
// in a template argument, `std::function<void([[maybe_unused]] int)>`. A pack
// is each element's parameter, `Ts const& ...xs`, named also when it is `_`,
// since an unnamed `int...` is a C variadic function's `int, ...`.
auto render_function_parameter(const type_parameter& parameter, const type_id& type,
                               spelling_options options) -> std::string {
    const auto unnamed = parameter.name.empty() || (parameter.name == "_" && !parameter.is_variadic);
    const auto name = unnamed ? std::string{}
        : std::string{parameter.is_variadic ? " ..." : " "} + cpp1_identifier(parameter.name);
    const auto parsed = spell(type, options);
    const auto spelled = spelling(parsed);
    auto result = std::string{};
    // A `forward` parameter is diagnosed.
    switch (parameter.passing) {
    case passing_style::in:
        result = parameter.dependent ? named_spelling(parsed, "const&" + name)
                                     : "cpp2::impl::in<" + spelled + ">" + name;
        break;
    case passing_style::in_ref: result = named_spelling(parsed, "const&" + name); break;
    case passing_style::copy:
        result = unnamed ? spelled
                         : named_spelling(parsed, parameter.is_variadic ? name : name.substr(1));
        break;
    case passing_style::inout: result = named_spelling(parsed, "&" + name); break;
    case passing_style::out: result = "cpp2::impl::out<" + spelled + ">" + name; break;
    case passing_style::move:
    case passing_style::forward: result = named_spelling(parsed, "&&" + name); break;
    }
    return result;
}

// `R(parameters)`, `R(parameters) noexcept`, or `R(*)(parameters)` below the pointer declarator `pointers`.
auto spell_function(const type_id& type, const std::string& pointers, spelling_options options)
    -> spelled_type {
    auto parameters = std::string{};
    for (std::size_t index = 0; index + 1 < type.children.size(); ++index) {
        if (!parameters.empty()) parameters += ", ";
        parameters += render_function_parameter(type.parameters[index], type.children[index],
                                                options);
    }
    const auto close = type.is_noexcept ? ") noexcept" : ")";
    // The function's declarator goes where the return type's declarator names
    // its declaration, so a returned function pointer nests around it. A
    // `forward T` return is a reference to `T`.
    auto result = spell(type.children.back(), options);
    const auto at = result.declarator.find(placeholder);
    result.declarator.replace(at, 1, (type.returns_forward ? "&" : "") +
        (pointers.empty() ? std::string(1, placeholder) + "(" + parameters + close
                          : "(" + pointers + placeholder + ")(" + parameters + close));
    return result;
}

auto spell(const type_id& type, spelling_options options) -> spelled_type {
    const auto& core = type.core();
    // The qualifiers of `const Ts...` apply to each element, as `Ts const...`.
    if (core.kind == type_kind::pack) {
        auto element = type;
        element.core() = core.children.front();
        auto result = spell(element, options);
        result.declarator.insert(result.declarator.find(placeholder), "...");
        return result;
    }
    // Cpp2 qualifiers read left to right, so Cpp1 spells them in reverse.
    auto qualifiers = std::vector<type_kind>{};
    for (const auto* current = &type; current != &core; current = &current->children.front()) {
        qualifiers.push_back(current->kind);
    }
    // A function type itself cannot be `const`.
    while (core.is_function() && !qualifiers.empty() &&
           qualifiers.back() == type_kind::constant) {
        qualifiers.pop_back();
    }
    auto declarator = std::string{};
    for (const auto qualifier : std::views::reverse(qualifiers)) {
        if (qualifier == type_kind::constant) {
            if (!declarator.empty()) declarator += ' ';
            declarator += "const";
        }
        else {
            declarator += '*';
        }
    }
    if (!declarator.empty() && declarator.back() != '*') declarator += ' ';
    if (core.is_function()) return spell_function(core, declarator, options);
    auto result = spelled_type{render_base(core, options), declarator + placeholder};
    if (needs_typename(core) || names_dependent_type(core, options)) {
        result.base = "typename " + result.base;
    }
    return result;
}

auto render(const type_id& type, spelling_options options) -> std::string {
    auto scope = lowering_detail::tag_scope{type.written()
        ? source_node(type.span, node_kind::type) : std::nullopt};
    return scope.close(spelling(spell(type, options)), piece_role::verbatim);
}

}

auto parenthesizes_argument(const type_id& type, std::size_t argument, const scope_model& scopes,
                            scope_point point) -> bool {
    if (type.kind != type_kind::name || type.components.empty() || !point.valid()) return false;
    const auto& arguments = type.components.back().arguments;
    if (argument >= arguments.size() || !is_empty_call(arguments[argument])) return false;
    auto name = std::string{type.is_global ? "::" : ""};
    for (const auto& component : type.components) {
        if (&component != &type.components.front()) name += "::";
        name += component.identifier;
    }
    const auto* found = scopes.lookup(name, point);
    if (found != nullptr) found = scopes.resolve(*found);
    return found != nullptr && scopes.takes_value_argument(*found, argument);
}

auto parenthesizes_argument(const type_id& type, std::size_t argument,
                            const lowering_context* context) -> bool {
    const auto* names = context_or_default(context).names;
    return names != nullptr && type.written() &&
        parenthesizes_argument(type, argument, names->scopes(),
                               names->scopes().at(type.span.begin));
}

// `type` with its names qualified where it is written, as by
// `qualify_dependent_types`, or null where none can be.
auto qualified_where_written(const type_id& type, const lowering_context* context)
    -> std::optional<type_id> {
    if (context == nullptr || context->names == nullptr || !type.written()) return std::nullopt;
    const auto& scopes = context->names->scopes();
    const auto point = scopes.at(type.span.begin);
    if (!point.valid()) return std::nullopt;
    auto qualifies = scopes.has_traits();
    for (const auto* scope = scopes.enclosing_type(point); scope != nullptr && !qualifies;
         scope = scopes.enclosing_type(scope->point())) {
        qualifies = !scope->bases.empty();
    }
    if (!qualifies) return std::nullopt;
    auto result = type;
    qualify_dependent_types(result, scopes, point, context, true);
    return result;
}

auto render_cpp1_type(const type_id& type, const lowering_context* context) -> std::string {
    if (const auto qualified = qualified_where_written(type, context)) {
        return render(*qualified, {false, context});
    }
    return render(type, {false, context});
}

auto render_cpp1_base_type(const type_id& type, const lowering_context* context) -> std::string {
    auto qualified = qualified_where_written(type, context);
    if (!qualified) return render(type, {false, context});
    qualified->is_dependent = type.is_dependent;
    return render(*qualified, {false, context});
}

auto render_cpp1_expression_type(const type_id& type, const lowering_context* context)
    -> std::string {
    return render(type, {true, context});
}

auto render_cpp1_type_declaration(const type_id& type, std::string_view name,
                                  const lowering_context* context) -> std::string {
    if (const auto qualified = qualified_where_written(type, context)) {
        return named_spelling(spell(*qualified, {false, context}), name);
    }
    return named_spelling(spell(type, {false, context}), name);
}

auto render_cpp1_type(std::string_view type, const lowering_context* context) -> std::string {
    return render_cpp1_type(parse_type(type), context);
}

auto render_cpp1_type_declaration(std::string_view type, std::string_view name,
                                  const lowering_context* context) -> std::string {
    return render_cpp1_type_declaration(parse_type(type), name, context);
}

auto render_cpp1_constraint(const type_id& constraint, std::string_view subject,
                            const lowering_context* context) -> std::string {
    if (constraint.is_operator()) {
        const auto joiner = constraint.kind == type_kind::union_type ? " || " : " && ";
        auto result = std::string{};
        for (const auto& child : constraint.children) {
            if (!result.empty()) result += joiner;
            const auto operand = render_cpp1_constraint(child, subject, context);
            result += child.is_operator() ? "(" + operand + ")" : operand;
        }
        return result;
    }
    auto result = render_cpp1_type(constraint, context);
    const auto open = result.find('<');
    if (open == std::string::npos) return result + "<" + std::string{subject} + ">";
    const auto empty = constraint.kind == type_kind::name &&
        constraint.components.back().arguments.empty();
    result.insert(open + 1, std::string{subject} + (empty ? "" : ", "));
    return result;
}

auto is_simple_type_specifier(const type_id& type, bool aliases) -> bool {
    if (needs_typename(type)) return false;
    if (type.kind == type_kind::name) return true;
    return type.kind == type_kind::fundamental &&
        render_base(type, {aliases, nullptr}).find(' ') == std::string::npos;
}

}
