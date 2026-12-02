#include <cppfrontier/include_policy.hpp>
#include <cppfrontier/pipeline.hpp>
#include <algorithm>
#include <array>
#include <cassert>
#include <cctype>
#include <charconv>
#include <functional>
#include <limits>
#include <list>
#include <map>
#include <optional>
#include <set>
#include <span>
#include <unordered_map>
#include <utility>
#include "ir_walk.hpp"
#include "lowering_detail.hpp"
#include "autodiff_metafunction.hpp"
#include "cpp1_expression_renderer.hpp"
#include "cpp1_text.hpp"
#include "generated_members.hpp"
#include "mentions.hpp"
#include "parser_context.hpp"

namespace cppfrontier {

using lowering_detail::line_text;

// The function body `output` that keeps statements on their source lines, the
// line at its end, where the function begins, and whether it is generated, so
// its generated statements are on its line.
struct line_anchor final {
    const line_text* output = nullptr;
    lowering_detail::line_counter lines;
    source_position function;
    bool generated = false;
};

// A type whose members are being rendered, and the type enclosing it.
struct enclosing_type final {
    const ir_declaration* type = nullptr;
    const enclosing_type* outer = nullptr;
};

// The options for the expressions at the current point, with the state of the
// function being rendered.
struct lowering_options final : cpp1_expression_options {
    const initialization_plan* plan = nullptr;
    // The last uses, by text, in a function with a `move that` parameter,
    // which include those of `that`; see `initialization_plan`.
    const last_use_map* that_last_uses = nullptr;
    // Keeps statements on their source lines.
    line_anchor* anchor = nullptr;
    // What a bare `return;` returns in a function with named return values.
    std::string named_return_value;
    // A return that computes no value, `return;` or `return name;`, first
    // runs the postconditions; otherwise the guard's destructor runs them.
    bool run_postconditions = false;
    // Experiment `defer`: the names that are read after a `return`, by the
    // defers registered so far in the enclosing blocks or by a postcondition,
    // which the guard checks after the defers.
    std::vector<std::string> deferred_names;
    // The function returns `-> forward`, a reference or by `decltype`, so a
    // returned name is the object itself unless it is the function's own.
    bool forwarding_return = false;
    // The function returns a reference, `-> forward T` or `-> forward_ref _`.
    bool reference_return = false;
    // The function has one typed return, so a returned expression list such
    // as `(1, 2)` is list-initialized.
    bool braced_return_list = false;
    // The declared `-> T` return type as it begins `return T{1, 2};`, so that a
    // list may call an explicit constructor, and as it begins `return T{x};`
    // for a grouped `(x)`.
    std::string braced_return_type;
    std::string grouped_return_type;
    // The declared `-> T` return type, whose `(x)` is returned as
    // `cpp2::impl::braced<T>(x)` where `T{x}` may take an `x` of type `T`
    // as an initializer_list's element.
    const type_id* declared_return_type = nullptr;
    // `[captures]<T>(params) mutable -> R`, which replaces the signature of the
    // function declaration standing in for a function expression.
    std::string lambda_head;
    // The constexpr member functions defined after all types.
    const std::set<const ir_declaration*>* members_defined_late = nullptr;
    // The member functions whose result type is deduced defined in their type.
    const std::set<const ir_declaration*>* deduced_members_in_class = nullptr;
    // The out-of-line object aliases defined right after their outermost type,
    // and after them the constexpr member functions that read them.
    const std::set<const ir_declaration*>* aliases_defined_early = nullptr;
    // In a `==` (constexpr) function or a function expression, whose
    // contracts may be checked in a constant evaluation.
    bool constant_evaluable = false;
    // A function definition that is the function's first declaration, which
    // carries its default arguments.
    bool first_declaration = false;
    // The output is a header, so a function defined outside its class and a
    // namespace-scope object are `inline`, to be defined in every translation
    // unit that includes it.
    bool inline_definitions = false;
    // The types whose members are being rendered, innermost first.
    const enclosing_type* enclosing_types = nullptr;
    // The Cpp1 label of the innermost enclosing loop when a jump from a nested
    // loop names it, and whether an enclosing loop is named so.
    std::string loop_label;
    bool in_jump_target = false;
};

namespace {

// Thrown, and caught by `emit_cpp1`, when declarations ordered ahead of those
// that name them are nested more than `max_nesting_depth` levels deep.
struct ordering_too_deep final {
    std::string first;
    source_span span;
};

// The declaration that those being ordered on this thread are ordered for,
// and how many levels deep they are.
thread_local const ir_declaration* ordering_first = nullptr;
thread_local int ordering_depth = 0;

// A level of ordering `declaration` ahead of the declaration that names it.
class ordering_level final {
public:
    explicit ordering_level(const ir_declaration& declaration) {
        if (ordering_depth == max_nesting_depth) {
            throw ordering_too_deep{ordering_first->name, ordering_first->span};
        }
        if (ordering_depth++ == 0) ordering_first = &declaration;
    }
    ~ordering_level() { --ordering_depth; }
    ordering_level(const ordering_level&) = delete;
    auto operator=(const ordering_level&) -> ordering_level& = delete;
};

auto ends_with_namespace_wildcard(std::string_view name) -> bool {
    return name.ends_with("::_");
}

auto render_name(std::string_view name) -> std::string {
    return cpp1_identifier(name);
}

// A qualified name `a::b` as written, with each identifier spelled as in Cpp1.
auto render_qualified_name(std::string_view name) -> std::string {
    const auto word = [](char value) {
        return value == '_' || std::isalnum(static_cast<unsigned char>(value)) != 0;
    };
    auto result = std::string{};
    for (auto position = std::size_t{0}; position < name.size();) {
        if (!word(name[position])) {
            result += name[position++];
            continue;
        }
        auto end = position;
        while (end < name.size() && word(name[end])) ++end;
        const auto identifier = name.substr(position, end - position);
        result += std::isdigit(static_cast<unsigned char>(identifier.front())) != 0
            ? std::string{identifier} : render_name(identifier);
        position = end;
    }
    return result;
}

auto render_using(std::string_view name) -> std::string {
    const auto namespace_wildcard = ends_with_namespace_wildcard(name);
    auto target = std::string{name};
    if (namespace_wildcard) target.resize(target.size() - 3);
    return "using " + (namespace_wildcard ? std::string{"namespace "} : std::string{}) +
        render_qualified_name(target) + ";";
}

// The head of a namespace definition; `_` is the unnamed namespace.
auto namespace_head(std::string_view name) -> std::string {
    return name == "_" ? "namespace" : "namespace " + render_name(name);
}

// A local named `_` gets a name unique by its position, as a namespace-scope
// object or data member does in the IR.
auto render_object_name(std::string_view name, source_position position) -> std::string {
    return name == "_" ? anonymous_object_name(position) : render_name(name);
}

auto render_parameter_name(const parameter& value, std::size_t ordinal) -> std::string {
    if (value.name == "_") return "unnamed_param_" + std::to_string(ordinal);
    return render_name(value.name);
}

// A Cpp1 template parameter `kind name = default_argument`.
struct cpp1_template_parameter final {
    std::string kind;
    // A non-type parameter's type.
    const type_id* value_type = nullptr;
    std::string name;
    std::string default_argument;
    bool is_variadic = false;
};

// A type alias's target is a type position.
auto alias_type_options(const cpp1_expression_options& options) -> type_parse_options {
    return {.type_operators = options.experiments.enabled("type-operators")};
}

auto render_default_argument(const parsed_expression& text, const type_id& type,
                             const scope_model* scopes = nullptr, scope_point point = {})
    -> std::string;

// A default value's names are looked up at `point`.
auto render_template_parameter(const template_parameter& parameter,
                               const scope_model* scopes = nullptr, scope_point point = {})
    -> cpp1_template_parameter {
    auto result = cpp1_template_parameter{};
    result.kind = parameter.is_type_parameter() ? "typename" : render_cpp1_type(parameter.type);
    result.name = render_name(parameter.name);
    if (!parameter.is_type_parameter()) result.value_type = &parameter.type;
    if (!parameter.default_type.empty()) {
        result.default_argument = render_cpp1_type(parameter.default_type);
    }
    else if (!parameter.default_value.empty()) {
        result.default_argument = render_default_argument(parameter.default_value, parameter.type,
                                                          scopes, point);
    }
    result.is_variadic = parameter.is_variadic;
    return result;
}

// `<kind name, ...>`; `suffix` keeps unnamed parameters of a member template
// distinct from those of its type.
auto render_template_parameter_list(const std::vector<cpp1_template_parameter>& parameters,
                                    std::string_view suffix = {}) -> std::string {
    auto result = std::string{"<"};
    for (auto index = std::size_t{0}; index < parameters.size(); ++index) {
        const auto& parameter = parameters[index];
        if (index != 0) result += ", ";
        auto name = parameter.name;
        if (name.empty()) name = "UnnamedTemplateParam" + std::to_string(index + 1) + std::string{suffix};
        // A function pointer declarator encloses the name: `int(*F)(int)`.
        if (parameter.value_type != nullptr &&
            !render_cpp1_type_declaration(*parameter.value_type, name).ends_with(name)) {
            result += render_cpp1_type_declaration(*parameter.value_type,
                                                   (parameter.is_variadic ? "..." : "") + name);
        }
        else {
            result += parameter.kind + (parameter.is_variadic ? " ..." : " ") + name;
        }
        if (!parameter.default_argument.empty()) result += " = " + parameter.default_argument;
    }
    return result + ">";
}

auto render_template_parameters(const std::vector<cpp1_template_parameter>& parameters,
                                std::string_view suffix = {}) -> std::string {
    if (parameters.empty()) return {};
    return "template" + render_template_parameter_list(parameters, suffix) + " ";
}

auto render_template_parameters(const std::vector<template_parameter>& parameters)
    -> std::string {
    auto rendered = std::vector<cpp1_template_parameter>{};
    for (const auto& parameter : parameters) rendered.push_back(render_template_parameter(parameter));
    return render_template_parameters(rendered);
}

// The template arguments `<T, Ts...>` naming a declaration's own template parameters.
auto render_template_arguments(const ir_declaration& type) -> std::string {
    if (type.template_parameters.empty()) return {};
    const auto suffix = type.scope == declaration_scope::type_scope ? "_" + type.name : "";
    auto result = std::string{"<"};
    for (auto index = std::size_t{0}; index < type.template_parameters.size(); ++index) {
        const auto& parameter = type.template_parameters[index];
        if (index != 0) result += ", ";
        auto name = render_name(parameter.name);
        if (name.empty()) name = "UnnamedTemplateParam" + std::to_string(index + 1) + suffix;
        result += name + (parameter.is_variadic ? "..." : "");
    }
    return result + ">";
}

auto parameter_unused_prefix(const parameter& value) -> std::string_view {
    return value.name == "_" ? "[[maybe_unused]] " : "";
}

// Adds the identifiers in `tokens` and their interpolations to `names`, except
// member names as in `x.name` other than the `f` of a UFCS call `x.f()` or
// `x.f<T>()`, which may call a free function; with `roots`, only the first
// part of a qualified name, `a` of `a::b`.
auto add_identifiers(const std::vector<expression_token>& tokens, std::set<std::string>& names,
                     bool roots = false) -> void {
    for (auto index = std::size_t{0}; index < tokens.size(); ++index) {
        if (tokens[index].kind == expression_token_kind::string) {
            for (const auto& nested : interpolated_expressions(tokens[index].text)) {
                add_identifiers(parse_expression_text(nested).tokens, names, roots);
            }
        }
        if (tokens[index].kind != expression_token_kind::identifier) continue;
        if (index > 0 && (tokens[index - 1].text == ".." ||
                          (tokens[index - 1].text == "." &&
                           (index + 1 == tokens.size() ||
                            (tokens[index + 1].text != "(" && tokens[index + 1].text != "<"))))) {
            continue;
        }
        auto text = std::string_view{tokens[index].text};
        if (roots) {
            if (text.starts_with("::")) text.remove_prefix(2);
            text = text.substr(0, text.find("::"));
        }
        names.emplace(text);
    }
}

// Adds the names in `type` to `names`, including each part of a qualified
// name, or with `roots` only its first part.
auto add_type_names(const type_id& type, std::set<std::string>& names, bool roots = false) -> void {
    switch (type.kind) {
    case type_kind::name:
        for (const auto& component : type.components) {
            if (!roots || &component == &type.components.front()) names.insert(component.identifier);
            for (const auto& argument : component.arguments) add_type_names(argument, names, roots);
        }
        break;
    case type_kind::decltype_of:
    case type_kind::expression:
    case type_kind::cpp1:
        add_identifiers(parse_expression_text(type.text).tokens, names, roots);
        break;
    default:
        for (const auto& child : type.children) add_type_names(child, names, roots);
    }
}

// The names that the declaration of `function` uses: in its template
// parameters, parameter and return types, default arguments and `requires`
// clause; with `roots`, only the first part of each qualified name.
auto signature_names(const declaration_signature& function, bool roots = false)
    -> std::set<std::string> {
    auto names = std::set<std::string>{};
    for (const auto& parameter : function.template_parameters) {
        add_type_names(parameter.type, names, roots);
        add_type_names(parameter.default_type, names, roots);
        add_type_names(parameter.constraint, names, roots);
        add_identifiers(parameter.default_value.tree().tokens, names, roots);
    }
    for (const auto& parameter : function.parameters) {
        add_type_names(parameter.type, names, roots);
        add_identifiers(parameter.default_value.tree().tokens, names, roots);
    }
    for (const auto& named : function.named_returns) add_type_names(named.value.type, names, roots);
    add_type_names(function.type, names, roots);
    add_identifiers(function.requires_clause.tree().tokens, names, roots);
    return names;
}

// The name that a using-declaration `using a::b;` declares, `b`.
auto using_declared_name(const ir_declaration& declaration) -> std::string {
    const auto& name = declaration.using_name;
    const auto separator = name.rfind("::");
    return separator == std::string::npos ? name : name.substr(separator + 2);
}

// The names in the source of each function expression of the program being
// lowered on this thread, by its name.
thread_local const std::map<std::string, std::set<std::string>, std::less<>>*
    program_function_expression_names = nullptr;

// The names that the in-class declaration of `member` uses: a function's
// signature, an object's type, an alias's value, also in the function
// expressions it holds, and those of a nested type's members.
auto member_declaration_names(const ir_declaration& member) -> std::set<std::string> {
    auto names = std::set<std::string>{};
    if (member.kind == declaration_kind::function) return signature_names(member);
    if (member.kind == declaration_kind::object) add_type_names(member.type, names);
    if (!member.alias.empty()) {
        add_identifiers(parse_expression_text(member.alias).tokens, names);
        auto held = std::set<std::string>{};
        for (const auto& name : names) {
            if (!is_function_expression_name(name) || program_function_expression_names == nullptr) {
                continue;
            }
            const auto found = program_function_expression_names->find(name);
            if (found != program_function_expression_names->end()) {
                held.insert(found->second.begin(), found->second.end());
            }
        }
        names.merge(held);
    }
    if (member.kind == declaration_kind::type) {
        for (const auto& nested : member.members) names.merge(member_declaration_names(nested));
    }
    return names;
}

// The first name of each qualified name in the template arguments of `type`,
// as `A` in `std::array<int, A::k>`, and each name in an expression argument,
// which may need that type complete.
auto add_argument_qualifiers(const type_id& type, std::set<std::string>& names) -> void {
    if (type.kind == type_kind::name) {
        for (const auto& component : type.components) {
            for (const auto& argument : component.arguments) {
                if (argument.kind == type_kind::name && argument.components.size() > 1 &&
                    !argument.is_global) {
                    names.insert(argument.components.front().identifier);
                }
                if (argument.kind == type_kind::expression) {
                    add_identifiers(parse_expression_text(argument.text).tokens, names, true);
                }
                add_argument_qualifiers(argument, names);
            }
        }
    }
    for (const auto& child : type.children) add_argument_qualifiers(child, names);
}

// The first name of each qualified name in `type` and its template arguments,
// as `T` in `T::inner`, and each name in an expression or `decltype`, whose
// type an alias of `type` needs complete.
auto add_qualifiers(const type_id& type, std::set<std::string>& names) -> void {
    add_argument_qualifiers(type, names);
    if (type.kind == type_kind::name && type.components.size() > 1 && !type.is_global) {
        names.insert(type.components.front().identifier);
    }
    if (type.kind == type_kind::decltype_of || type.kind == type_kind::expression) {
        add_identifiers(parse_expression_text(type.text).tokens, names, true);
    }
    for (const auto& child : type.children) add_qualifiers(child, names);
}

// For each type template of the program being lowered on this thread, by name,
// whether it holds each template parameter whole, the last for each argument
// of a trailing pack.
thread_local const std::map<std::string, std::vector<bool>, std::less<>>* program_template_holds =
    nullptr;

// The first name of each type that an object of `type` holds whole: not
// through a pointer or a template argument, other than one of a standard
// type that holds its arguments (`std::optional`, `std::variant`,
// `std::expected`, `std::pair`, `std::tuple`, `std::array`) or of a type
// template of the program that holds that parameter whole, so a type that
// needs it complete, and of each qualified name in its template arguments.
// Written in the type `scope`, a name it qualifies, `scope::Inner`, holds its
// nested type `Inner`.
auto add_held_type_names(const type_id& type, std::set<std::string>& names,
                         std::string_view scope = {}) -> void {
    add_argument_qualifiers(type, names);
    if (type.kind == type_kind::name) {
        const auto nested = type.components.size() > 1 && !scope.empty() &&
            type.components.front().identifier == scope;
        names.insert(type.components[nested ? 1 : 0].identifier);
    }
    if (type.kind == type_kind::name && type.components.size() == 2 &&
        type.components.front().identifier == "std" &&
        std::set<std::string_view>{"optional", "variant", "expected", "pair", "tuple",
                                   "array"}.contains(type.components.back().identifier)) {
        for (const auto& argument : type.components.back().arguments) {
            add_held_type_names(argument, names, scope);
        }
    }
    if (type.kind == type_kind::name && program_template_holds != nullptr &&
        type.components.front().identifier != "std") {
        const auto& last = type.components.back();
        const auto found = program_template_holds->find(last.identifier);
        if (found != program_template_holds->end() && !found->second.empty()) {
            for (std::size_t index = 0; index < last.arguments.size(); ++index) {
                if (found->second[std::min(index, found->second.size() - 1)]) {
                    add_held_type_names(last.arguments[index], names, scope);
                }
            }
        }
    }
    if (type.kind == type_kind::constant || type.kind == type_kind::union_type ||
        type.kind == type_kind::pack) {
        for (const auto& child : type.children) add_held_type_names(child, names, scope);
    }
}

// The names in `type`, but those it only points to, by `*T` or a standard
// smart pointer, or holds in a `std::vector`, `std::list` or
// `std::forward_list`, which an object of `type` may hold while they are
// incomplete.
auto add_unpointed_names(const type_id& type, std::set<std::string>& names) -> void {
    if (type.kind == type_kind::pointer) return;
    if (type.kind == type_kind::name) {
        if (type.components.size() == 2 && type.components.front().identifier == "std" &&
            std::set<std::string_view>{"unique_ptr", "shared_ptr", "weak_ptr", "vector", "list",
                                       "forward_list"}.contains(
                type.components.back().identifier)) {
            return;
        }
        for (const auto& component : type.components) {
            names.insert(component.identifier);
            for (const auto& argument : component.arguments) add_unpointed_names(argument, names);
        }
    }
    if (type.kind == type_kind::decltype_of || type.kind == type_kind::expression ||
        type.kind == type_kind::cpp1) {
        detail::for_each_word(type.text, [&](std::string_view word) { names.emplace(word); });
    }
    for (const auto& child : type.children) add_unpointed_names(child, names);
}

// For each type alias of the program being lowered on this thread, by name,
// the first names of the types it holds whole, through other aliases too.
thread_local const std::map<std::string, std::set<std::string>, std::less<>>* program_alias_types =
    nullptr;

// The types that a type alias named `name` holds whole, which a type that
// holds the alias whole needs complete as it needs those named directly; none
// for a name that is not an alias.
auto alias_types(std::string_view name) -> const std::set<std::string>& {
    static const auto none = std::set<std::string>{};
    if (program_alias_types == nullptr) return none;
    const auto found = program_alias_types->find(name);
    return found == program_alias_types->end() ? none : found->second;
}

// Sets `program_template_holds` and `program_alias_types` for `program` while
// it is lowered.
class program_alias_types_scope final {
public:
    explicit program_alias_types_scope(const ir_program& program)
        : previous_{program_alias_types}, previous_holds_{program_template_holds} {
        // Each type template, after the templates its data members, bases or
        // value name.
        auto templates = std::map<std::string, std::vector<const ir_declaration*>, std::less<>>{};
        ir_detail::visit_declarations(program.declarations, [&](const ir_declaration& value) {
            if (value.kind != declaration_kind::type || value.template_parameters.empty()) return;
            templates[value.name].push_back(&value);
            auto& held = holds_[value.name];
            held.resize(std::max(held.size(), value.template_parameters.size()));
        });
        program_template_holds = &holds_;
        auto visited = std::set<std::string_view>{};
        const auto compute = [&](const auto& self, std::string_view name) -> void {
            if (!visited.insert(name).second) return;
            for (const auto* value : templates.find(name)->second) {
                auto types = std::vector<type_id>{};
                if (!value->alias.empty()) types.push_back(parse_type(value->alias));
                for (const auto& member : value->members) {
                    if (member.kind == declaration_kind::object && !member.is_lazy) {
                        types.push_back(member.type);
                    }
                }
                const auto visit_names = [&](const auto& inner, const type_id& type) -> void {
                    for (const auto& component : type.components) {
                        const auto found = templates.find(component.identifier);
                        if (found != templates.end()) self(self, found->first);
                        for (const auto& argument : component.arguments) inner(inner, argument);
                    }
                    for (const auto& child : type.children) inner(inner, child);
                };
                auto names = std::set<std::string>{};
                for (const auto& type : types) {
                    visit_names(visit_names, type);
                    add_held_type_names(type, names);
                }
                auto& held = holds_.find(name)->second;
                for (std::size_t index = 0; index < value->template_parameters.size(); ++index) {
                    if (names.contains(value->template_parameters[index].name)) held[index] = true;
                }
            }
        };
        for (const auto& [name, unused] : templates) compute(compute, name);
        auto direct = std::map<std::string, std::set<std::string>, std::less<>>{};
        ir_detail::visit_declarations(program.declarations, [&](const ir_declaration& value) {
            if (value.kind != declaration_kind::type || value.alias.empty()) return;
            auto& held = direct[value.name];
            add_held_type_names(parse_type(value.alias), held);
            for (const auto& parameter : value.template_parameters) held.erase(parameter.name);
        });
        // Each alias after the aliases it holds; one in a cycle adds nothing
        // for the alias that leads back to it.
        auto seen = std::set<std::string>{};
        auto done = std::set<std::string>{};
        for (const auto& [root, unused] : direct) {
            for (auto pending = std::vector<std::pair<const std::string*, bool>>{{&root, false}};
                 !pending.empty();) {
                const auto [name, ready] = pending.back();
                pending.pop_back();
                if (ready) {
                    auto& types = types_[*name];
                    for (const auto& held : direct.find(*name)->second) {
                        if (!direct.contains(held)) types.insert(held);
                        else if (done.contains(held)) {
                            const auto& more = types_[held];
                            types.insert(more.begin(), more.end());
                        }
                    }
                    done.insert(*name);
                    continue;
                }
                if (!seen.insert(*name).second) continue;
                pending.push_back({name, true});
                for (const auto& held : direct.find(*name)->second) {
                    const auto found = direct.find(held);
                    if (found != direct.end() && !seen.contains(held)) {
                        pending.push_back({&found->first, false});
                    }
                }
            }
        }
        program_alias_types = &types_;
    }
    ~program_alias_types_scope() {
        program_alias_types = previous_;
        program_template_holds = previous_holds_;
    }
    program_alias_types_scope(const program_alias_types_scope&) = delete;
    auto operator=(const program_alias_types_scope&) -> program_alias_types_scope& = delete;

private:
    std::map<std::string, std::set<std::string>, std::less<>> types_;
    const std::map<std::string, std::set<std::string>, std::less<>>* previous_;
    std::map<std::string, std::vector<bool>, std::less<>> holds_;
    const std::map<std::string, std::vector<bool>, std::less<>>* previous_holds_;
};

// The names of the types that `member` needs complete where it is defined:
// an object's type, and those of a nested type's objects and bases, and the
// types an alias among them holds whole. `member` is declared in the type
// `scope`, if any.
auto complete_type_names(const ir_declaration& member, std::string_view scope = {})
    -> std::set<std::string> {
    // The names as written, where a type's template parameters and member
    // aliases hide the program's aliases of those names.
    const auto written = [&](const auto& self, const ir_declaration& value) -> std::set<std::string> {
        auto names = std::set<std::string>{};
        if (value.kind == declaration_kind::object && !value.is_lazy) {
            add_held_type_names(value.type, names, scope);
        }
        if (value.kind == declaration_kind::type && value.alias.empty()) {
            for (const auto& nested : value.members) names.merge(self(self, nested));
            for (const auto& parameter : value.template_parameters) names.erase(parameter.name);
            for (const auto& nested : value.members) {
                if (nested.kind == declaration_kind::type && !nested.alias.empty() &&
                    names.erase(nested.name) != 0) {
                    add_held_type_names(parse_type(nested.alias), names);
                }
            }
        }
        return names;
    };
    auto names = written(written, member);
    // A member function's result struct `f_ret`, declared with it, holds its
    // named return values.
    if (member.kind == declaration_kind::function && member.named_returns.size() > 1 &&
        member.scope == declaration_scope::type_scope) {
        for (const auto& named : member.named_returns) add_held_type_names(named.value.type, names);
        for (const auto& parameter : member.template_parameters) names.erase(parameter.name);
    }
    for (const auto& name : std::vector<std::string>(names.begin(), names.end())) {
        const auto& types = alias_types(name);
        names.insert(types.begin(), types.end());
    }
    return names;
}

// The nested types of `type` that need it complete, as a base or a member held
// whole, directly or through another such nested type: each is declared in
// `type` and defined after it, following the others it holds.
auto nested_types_defined_after(const ir_declaration& type)
    -> std::vector<const ir_declaration*> {
    auto held = std::map<const ir_declaration*, std::set<std::string>>{};
    for (const auto& member : type.members) {
        if (member.kind == declaration_kind::type && member.alias.empty()) {
            held.emplace(&member, complete_type_names(member, type.name));
        }
    }
    // Each name a nested type holds whole, with that type.
    auto holders = std::multimap<std::string, const ir_declaration*>{};
    for (const auto& [member, names] : held) {
        for (const auto& name : names) holders.emplace(name, member);
    }
    // The names of the nested types that hold `type`, or one of these, whole.
    auto after = std::set<std::string>{};
    for (auto pending = std::vector<std::string>{type.name}; !pending.empty();) {
        const auto name = std::move(pending.back());
        pending.pop_back();
        for (auto [entry, last] = holders.equal_range(name); entry != last; ++entry) {
            if (after.insert(entry->second->name).second) pending.push_back(entry->second->name);
        }
    }
    // The index of each member of `type`, by name.
    auto by_name = std::multimap<std::string_view, std::size_t>{};
    for (std::size_t index = 0; index < type.members.size(); ++index) {
        by_name.emplace(type.members[index].name, index);
    }
    auto order = std::vector<const ir_declaration*>{};
    auto placed = std::set<const ir_declaration*>{};
    const auto place = [&](const auto& self, const ir_declaration& member) -> void {
        if (!held.contains(&member) || !after.contains(member.name) ||
            !placed.insert(&member).second) {
            return;
        }
        const auto level = ordering_level{member};
        auto named = std::vector<std::size_t>{};
        for (const auto& name : held.at(&member)) {
            for (auto [entry, last] = by_name.equal_range(name); entry != last; ++entry) {
                named.push_back(entry->second);
            }
        }
        std::ranges::sort(named);
        for (const auto index : named) self(self, type.members[index]);
        order.push_back(&member);
    };
    for (const auto& member : type.members) place(place, member);
    return order;
}

// The names in the template parameter types, constraints and `requires`
// clause of `declaration`, other than its own; with `roots`, only the first
// part of each qualified name.
auto template_head_names(const ir_declaration& declaration, bool roots = false)
    -> std::set<std::string> {
    auto names = std::set<std::string>{};
    for (const auto& parameter : declaration.template_parameters) {
        add_type_names(parameter.type, names, roots);
        add_type_names(parameter.constraint, names, roots);
    }
    add_identifiers(declaration.requires_clause.tree().tokens, names, roots);
    names.erase(declaration.name);
    return names;
}

// Adds each qualifier in `tokens`, as `N` and `A` in `N::A::k`.
auto add_qualifiers(const std::vector<expression_token>& tokens, std::set<std::string>& names)
    -> void {
    for (std::size_t index = 0; index + 1 < tokens.size(); ++index) {
        if (tokens[index].kind == expression_token_kind::identifier &&
            tokens[index + 1].text == "::") {
            names.insert(tokens[index].text);
        }
    }
}

// Adds the first name of each operand of `sizeof` or `alignof` in `tokens`,
// as `A` in `sizeof(A)` or `sizeof(A::B)`.
auto add_size_operands(const std::vector<expression_token>& tokens, std::set<std::string>& names)
    -> void {
    for (std::size_t index = 0; index + 2 < tokens.size(); ++index) {
        if ((tokens[index].text == "sizeof" || tokens[index].text == "alignof") &&
            tokens[index + 1].text == "(" &&
            tokens[index + 2].kind == expression_token_kind::identifier) {
            const auto& text = tokens[index + 2].text;
            names.insert(text.substr(0, text.find("::")));
        }
    }
}

// The names in the template parameter defaults of `declaration` that may need
// a type complete: each qualifier of a default type, as `A` in
// `T: type = N::A::B`, the first part of each qualified name in its template
// arguments, and each name in a default value, as `A` in `N: int = A::k` or
// `sizeof(A)`.
auto default_complete_names(const ir_declaration& declaration) -> std::set<std::string> {
    auto names = std::set<std::string>{};
    for (const auto& parameter : declaration.template_parameters) {
        const auto& type = parameter.default_type;
        if (type.kind == type_kind::name) {
            for (std::size_t index = 0; index + 1 < type.components.size(); ++index) {
                names.insert(type.components[index].identifier);
            }
        }
        add_argument_qualifiers(type, names);
        add_identifiers(parameter.default_value.tree().tokens, names, true);
    }
    return names;
}

// The names that qualify a name in the initializers of the data members and
// the values of the constants of `type`, which need them complete, as `T` in
// `v: int = T::k();`.
auto initializer_qualifiers(const ir_declaration& type) -> std::set<std::string> {
    auto names = std::set<std::string>{};
    for (const auto& member : type.members) {
        if (member.kind != declaration_kind::object) continue;
        const auto value = member.alias.empty() ? std::vector<expression_token>{}
                                                : parse_expression_text(member.alias).tokens;
        const auto& tokens = member.alias.empty() ? member.body.tree().tokens : value;
        for (std::size_t index = 0; index + 1 < tokens.size(); ++index) {
            if (tokens[index].kind == expression_token_kind::identifier &&
                tokens[index + 1].text == "::") {
                names.insert(tokens[index].text);
            }
        }
    }
    return names;
}

// The names in the template parameter defaults of `declaration`.
auto template_default_names(const ir_declaration& declaration) -> std::set<std::string> {
    auto names = std::set<std::string>{};
    for (const auto& parameter : declaration.template_parameters) {
        add_type_names(parameter.default_type, names);
        add_identifiers(parameter.default_value.tree().tokens, names);
    }
    return names;
}

auto mentions_template_parameter(const std::vector<template_parameter>& parameters,
                                 const type_id& type) -> bool {
    return std::any_of(parameters.begin(), parameters.end(), [&](const auto& parameter) {
        return !parameter.name.empty() && mentions_name(type, parameter.name);
    });
}

// A type naming any of the function's template parameters, including a
// non-type one such as `N` in `std::array<T, N>`: `cpp2::impl::in<...>` would
// make it non-deducible.
auto is_dependent_parameter_type(const declaration_signature& declaration, const type_id& type)
    -> bool {
    return mentions_template_parameter(declaration.template_parameters, type);
}

// A function expression's type naming a template parameter of a function
// template it is written in, which is `T const&` as in that function and in
// every function type written there.
auto names_enclosing_function_template_parameter(const ir_declaration& declaration,
                                                 const type_id& type) -> bool {
    const auto& names = declaration.enclosing_function_template_names;
    return std::any_of(names.begin(), names.end(),
        [&](const std::string& name) { return mentions_name(type, name); });
}

auto is_member_that(const ir_declaration& declaration, std::size_t index) -> bool {
    return declaration.scope == declaration_scope::type_scope && index == 1 &&
        that_parameter(declaration) != nullptr;
}

auto is_empty_initializer(std::string_view text) -> bool {
    auto first = std::size_t{0};
    while (first < text.size() && std::isspace(static_cast<unsigned char>(text[first]))) ++first;
    auto last = text.size();
    while (last > first && std::isspace(static_cast<unsigned char>(text[last - 1]))) --last;
    if (last - first < 2) return false;
    const auto opening = text[first];
    const auto closing = text[last - 1];
    if (!((opening == '(' && closing == ')') || (opening == '{' && closing == '}'))) {
        return false;
    }
    for (auto position = first + 1; position < last - 1; ++position) {
        if (!std::isspace(static_cast<unsigned char>(text[position]))) return false;
    }
    return true;
}

// The expression `parsed` holds when it is one, else its root sequence.
auto single_expression(const expression_text& parsed) -> const expression& {
    return parsed.root.kind == expression_kind::sequence && parsed.root.children.size() == 1
        ? parsed.root.children.front() : parsed.root;
}

// Whether `text` is one parenthesized expression list, such as `(1, 2)`.
auto is_expression_list(const parsed_expression& text) -> bool {
    const auto& root = single_expression(text.tree());
    return root.kind == expression_kind::group && root.first == 0 &&
        root.last == text.tree().tokens.size();
}

auto render_object_initializer(const parsed_expression& text,
                               cpp1_expression_options expression_options) -> std::string {
    if (text.empty() || is_empty_initializer(text.source())) return "{}";
    if (is_expression_list(text)) {
        const auto rendered = render_cpp1_expression(text, expression_options);
        return "{" + (rendered.size() >= 2 && rendered.front() == '(' &&
                      rendered.back() == ')'
            ? rendered.substr(1, rendered.size() - 2) : rendered) + "}";
    }
    const auto rendered = render_cpp1_expression(text, expression_options);
    if (rendered.size() >= 2 && rendered.front() == '{' && rendered.back() == '}') {
        return rendered;
    }
    return "{" + rendered + "}";
}

// Whether `text` is a list `(a, b)` of two or more elements or a pack
// expansion `(xs...)`; `(x)` and `(x,)` are grouping. Cpp2 has no comma
// operator, so a list is list-initialized.
auto is_list_expression(const parsed_expression& text) -> bool {
    const auto& tree = text.tree();
    const auto& root = single_expression(tree);
    if (root.kind != expression_kind::group || root.first != 0 ||
        root.last != tree.tokens.size()) {
        return false;
    }
    return !root.children.empty() && is_list_group(tree.tokens, root);
}

// The type whose definition the types being rendered on this thread are
// moved ahead of; it and the types declared after it are not yet defined.
thread_local const ir_declaration* moving_ahead_of = nullptr;

class moving_ahead_scope final {
public:
    explicit moving_ahead_scope(const ir_declaration& user)
        : previous_{std::exchange(moving_ahead_of, &user)} {}
    ~moving_ahead_scope() { moving_ahead_of = previous_; }
    moving_ahead_scope(const moving_ahead_scope&) = delete;
    auto operator=(const moving_ahead_scope&) -> moving_ahead_scope& = delete;

private:
    const ir_declaration* previous_;
};

// Whether `type` names a type declared here at or after `from`, other than one
// of `enclosing`, outside a pointer, a standard smart pointer or a function
// type: one that may not be defined yet.
auto names_undefined_type(const type_id& type, const scope_model& scopes, scope_point point,
                          const enclosing_type* enclosing, source_position from) -> bool {
    if (type.kind == type_kind::pointer || type.kind == type_kind::function) return false;
    if (type.kind == type_kind::name) {
        const auto& first = type.components.front().identifier;
        if (type.components.size() == 2 && first == "std" &&
            std::set<std::string_view>{"unique_ptr", "shared_ptr", "weak_ptr"}.contains(
                type.components.back().identifier)) {
            return false;
        }
        auto name = std::string{};
        for (const auto& component : type.components) {
            name += (name.empty() ? "" : "::") + component.identifier;
            for (const auto& argument : component.arguments) {
                if (names_undefined_type(argument, scopes, point, enclosing, from)) return true;
            }
        }
        const auto* found = first == "std" ? nullptr : scopes.lookup(name, point);
        const auto* named = found != nullptr && found->kind == scope_model::entry_kind::type
            ? scopes.aliased(*found) : nullptr;
        if (named != nullptr && std::pair{named->span.begin.line, named->span.begin.column} >=
                std::pair{from.line, from.column}) {
            auto inside = false;
            for (const auto* outer = enclosing; !inside && outer != nullptr; outer = outer->outer) {
                inside = outer->type->symbol == named->symbol;
            }
            if (!inside) return true;
        }
    }
    return std::ranges::any_of(type.children, [&](const type_id& child) {
        return names_undefined_type(child, scopes, point, enclosing, from);
    });
}

// Whether the data member `member` is a `std::vector`, `std::list` or
// `std::forward_list` default-initialized by `()` that holds a type that may
// not be defined yet: one declared after its outermost enclosing type or, as
// that type moves ahead of an earlier one, after that one (two types that
// hold each other in vectors). It has no default member initializer, which
// would name the container's constructor where that type is incomplete,
// which the standard library forbids; default initialization constructs it
// as `{}` does, also for a `const` one or one named through an alias.
auto default_holds_incomplete(const ir_declaration& member, const scope_model* scopes,
                              const enclosing_type* enclosing) -> bool {
    if (scopes == nullptr || enclosing == nullptr || !is_empty_initializer(member.body.source())) {
        return false;
    }
    const auto point = scopes->inside(member.symbol);
    auto type = unaliased(member.type, *scopes, point);
    while (type.kind == type_kind::constant && !type.children.empty()) {
        auto held = std::move(type.children.front());
        type = std::move(held);
    }
    if (type.kind != type_kind::name || type.components.size() != 2 ||
        type.components.front().identifier != "std" ||
        !std::set<std::string_view>{"vector", "list", "forward_list"}.contains(
            type.components.back().identifier)) {
        return false;
    }
    auto outermost = enclosing;
    while (outermost->outer != nullptr) outermost = outermost->outer;
    const auto from = (moving_ahead_of != nullptr ? moving_ahead_of : outermost->type)->span.begin;
    return std::ranges::any_of(type.components.back().arguments, [&](const type_id& argument) {
        return names_undefined_type(argument, *scopes, point, enclosing, from);
    });
}

// Whether `text` is list-initialized where a braced list is expected: `()`, or
// a parenthesized expression list.
auto is_braced_initializer(const parsed_expression& text) -> bool {
    return is_empty_initializer(text.source()) || is_expression_list(text);
}

// Whether `text` is a list, `()` or `(a, b)`; `(x)` is grouping.
auto is_list_initializer(const parsed_expression& text) -> bool {
    return is_empty_initializer(text.source()) || is_list_expression(text);
}

// An initializer rendered once: a list `()`, `(a, b)` or `((a, b))` braced,
// `{a, b}`, or `single`, the one value of `x` or `(x)`, without the
// parentheses.
struct rendered_initializer final {
    std::string text;
    bool single = false;
};

auto render_initializer(const parsed_expression& text, cpp1_expression_options options)
    -> rendered_initializer {
    if (text.empty() || is_list_initializer(text)) {
        return {render_object_initializer(text, options)};
    }
    auto rendered = render_cpp1_expression(text, options);
    if (is_expression_list(text)) {
        if (rendered.size() >= 2 && rendered.front() == '(' && rendered.back() == ')') {
            rendered = rendered.substr(1, rendered.size() - 2);
        }
        // A grouped list `((a, b))` is the one element `{{a, b}}`.
        const auto nested = rendered.size() >= 2 && rendered.front() == '{' &&
            rendered.back() == '}';
        return nested ? rendered_initializer{"{" + rendered + "}"}
                      : rendered_initializer{std::move(rendered), true};
    }
    if (rendered.size() >= 2 && rendered.front() == '{' && rendered.back() == '}') {
        return {std::move(rendered)};
    }
    return {std::move(rendered), true};
}

// Whether `T{x}` initializing `type` from the one value `text` may take an
// `x` that is already a `T` as the one element of an initializer_list.
auto initializes_through_braced(const type_id& type, const parsed_expression& text,
                                const cpp1_expression_options& options) -> bool {
    return !text.empty() && initializes_through_braced(type, text.tree().tokens,
        single_expression(text.tree()), options.scopes, options.point);
}

// `cpp2::impl::braced<T>(x)`, which is `T{x}` unless `x` is already a `T`.
auto braced_call(const type_id& type, std::string_view value) -> std::string {
    return "cpp2::impl::braced<" + render_cpp1_type(type) + ">(" + std::string{value} + ")";
}

// The initializer after the declarator of an object of `type`: a list is
// braced, `{a, b}`; one value `x` or `(x)` is `= x` for a deduced type, so
// `auto w = v;` copies `v`, `= cpp2::impl::braced<T>(x)` where `T{x}` may take
// an `x` of type `T` as an initializer_list's element, and otherwise `{x}`,
// which rejects narrowing and may call an explicit constructor.
auto render_declared_initializer(const parsed_expression& text, const type_id& type,
                                 cpp1_expression_options options) -> std::string {
    auto value = render_initializer(text, options);
    if (!value.single) return std::move(value.text);
    if (type.is_wildcard()) return "= " + value.text;
    if (initializes_through_braced(type, text, options)) return "= " + braced_call(type, value.text);
    return "{" + value.text + "}";
}

// The default initializer of a data member of `type`, as for an object,
// except that one value of a type that may be a reference is
// `= cpp2::impl::braced<T>(x)`, which rejects binding a temporary that the
// member would outlive.
auto render_member_initializer(const parsed_expression& text, const type_id& type,
                               cpp1_expression_options options) -> std::string {
    if (text.empty() || is_list_initializer(text) ||
        !may_be_reference_type(type, options.scopes, options.point)) {
        return render_declared_initializer(text, type, std::move(options));
    }
    auto value = render_initializer(text, options);
    return value.single ? "= " + braced_call(type, value.text) : std::move(value.text);
}

// The value `T{x}` of `type`, spelled `spelling{x}`, from `text`: as
// `cpp2::impl::braced<T>(x)` for one value where `T{x}` may take an `x` of
// type `T` as an initializer_list's element.
auto render_typed_initializer(const parsed_expression& text, const type_id& type,
                              std::string_view spelling, cpp1_expression_options options)
    -> std::string {
    auto value = render_initializer(text, options);
    if (!value.single) return std::string{spelling} + value.text;
    if (!text.empty() && value_initializes_through_braced(type, text.tree().tokens,
            single_expression(text.tree()), options.scopes, options.point)) {
        return braced_call(type, value.text);
    }
    return std::string{spelling} + "{" + value.text + "}";
}

// A returned list `(a, b)` or `(x)` of a function with one typed return,
// whose return type `function` holds.
auto render_returned_initializer(const parsed_expression& text, const lowering_options& function,
                                 const cpp1_expression_options& options) -> std::string {
    if (is_list_initializer(text) || function.declared_return_type == nullptr) {
        return (is_list_initializer(text) ? function.braced_return_type
                                          : function.grouped_return_type) +
            render_object_initializer(text, options);
    }
    // A type that may be a reference, also an enclosing type's template
    // parameter, is `cpp2::impl::braced<T>(x)`, which binds one and may call
    // an explicit constructor, or for a constant
    // `cpp2::impl::braced_constant<T>{x}`, which also binds one, and is `T{x}`
    // for another type, whose narrowing checks the constant's value.
    const auto& type = *function.declared_return_type;
    const auto constant = !text.empty() &&
        is_constant_value(text.tree().tokens, single_expression(text.tree()), options.scopes,
                          options.point);
    if (function.grouped_return_type.empty() ||
        (constant && may_be_reference_type(type, options.scopes, options.point, true))) {
        const auto value = render_initializer(text, options).text;
        return constant ? "cpp2::impl::braced_constant<" + render_cpp1_type(type) + ">{" + value + "}"
                        : braced_call(type, value);
    }
    return render_typed_initializer(text, type, function.grouped_return_type, options);
}

// `T` as it begins `T{items}`, or `std::type_identity_t<T>` when `T` is not a
// simple type specifier, such as `int const*`.
auto value_initialized_type(const type_id& type) -> std::string {
    const auto spelling = render_cpp1_type(type);
    return is_simple_type_specifier(type) ? spelling : "std::type_identity_t<" + spelling + ">";
}

// The type that a braced value initializing `type` names, or empty for a
// deduced type or a reference (`cpp1_ref<T>` or an alias of one), which a
// braced value binds and `T{x}` does not.
auto braced_value_type(const type_id& type, const scope_model* scopes, scope_point point)
    -> std::string {
    const auto reference = scopes != nullptr ? is_reference_type(type, *scopes, point)
        : type.kind == type_kind::name && !type.components.empty() &&
            (type.components.back().identifier == "cpp1_ref" ||
             type.components.back().identifier == "cpp1_rvalue_ref");
    return type.core().is_wildcard() || reference ? std::string{} : value_initialized_type(type);
}

// The type that a grouped `(x)` initializing `type` names, also empty for a
// `decltype` type or one of `parameters`, which may be a reference that `{x}`
// binds (`forward x: T` deduces one).
auto grouped_value_type(const type_id& type, const scope_model* scopes, scope_point point,
                        const std::vector<template_parameter>& parameters = {}) -> std::string {
    const auto names_parameter = type.kind == type_kind::name && type.components.size() == 1 &&
        !type.components.front().has_arguments &&
        std::ranges::any_of(parameters, [&](const template_parameter& parameter) {
            return parameter.name == type.components.front().identifier;
        });
    return type.kind == type_kind::decltype_of || names_parameter
        ? std::string{} : braced_value_type(type, scopes, point);
}

// `= 5` stays an expression; `= (1, 2)`, `= (x)` and `= ()` initialize a
// declared type, as `T{1, 2}`, so that they may call an explicit constructor,
// and `= (x)` of a deduced type is `x`.
// One holding a UFCS call or a function expression, also in the type of `T{}`,
// is parenthesized: GCC ends a member's default argument in a type body at the
// first `, name =` in a lambda's template head, such as the UFCS lambda's
// `, bool IsNothrow =`.
auto render_default_argument(const parsed_expression& text, const type_id& type,
                             const scope_model* scopes, scope_point point) -> std::string {
    auto options = cpp1_expression_options{};
    options.nonlocal = true;
    if (scopes != nullptr && point.valid()) {
        options.scopes = scopes;
        options.point = point;
    }
    auto result = is_list_initializer(text)
        ? braced_value_type(type, options.scopes, options.point) +
            render_object_initializer(text, options)
        : is_braced_initializer(text) && !type.is_wildcard()
        ? render_typed_initializer(text, type,
                                   grouped_value_type(type, options.scopes, options.point), options)
        : render_cpp1_expression(text, options);
    const auto holds = [&](std::string_view text) {
        return result.find(text) != std::string::npos;
    };
    if (holds("CPP2_UFCS") || holds("__cpp2_function_expression_")) return "(" + result + ")";
    return result;
}

// Options for an initializer or alias outside a function body.
auto nonlocal_options(cpp1_expression_options options) -> cpp1_expression_options {
    options.nonlocal = true;
    return options;
}

// The requires clause of `declaration`, whose names `scopes` finds inside it.
// `wrapped` holds the deferred locals and `out` parameters the clause may
// name in `decltype`. `x.f()` is a member call, as in `decltype`: a UFCS call
// would be a lambda, which differs in each declaration of the template.
auto render_requires_clause(
    const ir_declaration& declaration, const scope_model* scopes,
    const wrapped_parameter_list& wrapped = {}) -> std::string {
    auto options = nonlocal_options({});
    if (scopes != nullptr && declaration.symbol != invalid_symbol) {
        options.scopes = scopes;
        options.point = scopes->inside(declaration.symbol);
    }
    options.member_calls = true;
    options.constant = true;
    options.wrapped_parameters = wrapped;
    return render_cpp1_expression(declaration.requires_clause, options);
}

// A loop's rendered `next` clause, one expression without a `;`, or with
// experiment `next-list` each item of a list `(a, b)`.
auto render_next_items(const parsed_expression& next, const cpp1_expression_options& options)
    -> std::vector<std::string> {
    auto items = options.experiments.enabled("next-list")
        ? render_cpp1_expression_items(next, options)
        : std::vector{render_cpp1_expression(next, options)};
    for (auto& item : items) {
        while (!item.empty() && (item.back() == ';' ||
               std::isspace(static_cast<unsigned char>(item.back())))) {
            item.pop_back();
        }
    }
    return items;
}

// The `next` items as statements on one line.
auto next_statements(const std::vector<std::string>& items) -> std::string {
    auto result = std::string{};
    for (const auto& item : items) result += item + "; ";
    return result;
}

// The `next` items as one expression; a list runs in a lambda, one statement
// per item, so they run in order.
auto next_expression(const std::vector<std::string>& items) -> std::string {
    return items.size() == 1 ? items.front() : "[&]{ " + next_statements(items) + "}()";
}

// `auto`, or `C auto` for a deduced type constrained by `is C`; Cpp1 has no
// `A & B auto`, so an operator constraint is asserted by the caller.
auto render_deduced_type(const type_id& type) -> std::string {
    const auto* constraint = type.constraint();
    if (constraint == nullptr || constraint->is_operator()) return "auto";
    return render_cpp1_type(*constraint) + " auto";
}

// Whether `type` is deduced, as `_` or with `_` below `*` and `const`.
auto has_deduced_type(const type_id& type) -> bool { return type.core().is_wildcard(); }

// A typed pack `xs...: X` whose type expands no template parameter pack, of
// the function or of an enclosing class (not for a `forward` pack, whose class
// type does not deduce, nor in an assignment, which takes one argument), takes
// any number of arguments convertible to `X`: `auto const& ...xs` with a
// constraint.
auto is_typed_pack(const ir_declaration& declaration, const parameter& parsed_parameter)
    -> bool {
    const auto expands = [&](const std::vector<template_parameter>& parameters) {
        return std::ranges::any_of(parameters, [&](const auto& value) {
            return value.is_variadic && expands_name(parsed_parameter.type, value.name);
        });
    };
    const auto expands_enclosing = [&] {
        return expands(declaration.owner_template_parameters) ||
            (!is_assignment(declaration) &&
             std::ranges::any_of(declaration.enclosing_packs, [&](const auto& name) {
                 return expands_name(parsed_parameter.type, name);
             }));
    };
    return parsed_parameter.is_variadic && !has_deduced_type(parsed_parameter.type) &&
        !expands(declaration.template_parameters) &&
        (parsed_parameter.passing == passing_style::forward || !expands_enclosing());
}

// `static_assert(...);` for an operator constraint on the deduced type of
// `name`, which `render_deduced_type` leaves out, or with `any` for every
// constraint; empty otherwise.
auto deduced_constraint_assertion(const type_id& type, const std::string& name, bool any = false)
    -> std::string {
    const auto* constraint = type.constraint();
    if (!type.is_wildcard() || constraint == nullptr || (!any && !constraint->is_operator())) {
        return {};
    }
    return "static_assert(" + render_cpp1_constraint(*constraint, "CPP2_TYPEOF(" + name + ")") +
        ");";
}

// Whether the statement or loop parameter `value` is a typed `forward` one,
// which is a forwarding reference, as a `forward` function parameter is.
auto is_typed_forward(const parameter& value) -> bool {
    return value.passing == passing_style::forward && !has_deduced_type(value.type);
}

// The assertions on a statement or loop parameter `value`: its operator
// constraint, or any constraint of a `forward` one, since `C auto&&` would
// check `C<T&>` for an lvalue; for a deduced `move` one, which is a forwarding
// reference, that it binds an rvalue; and for a typed `forward` one, that it
// binds a value convertible to its type; as for function parameters.
auto statement_parameter_assertions(const parameter& value) -> std::string {
    const auto name = render_parameter_name(value, 1);
    auto result = deduced_constraint_assertion(value.type, name,
                                               value.passing == passing_style::forward);
    const auto add = [&](const std::string& assertion) {
        result += std::string{result.empty() ? "" : " "} + assertion;
    };
    if (value.passing == passing_style::move && value.type.is_wildcard()) {
        add("static_assert(!std::is_lvalue_reference_v<decltype(" + name +
            ")>, \"a 'move' parameter takes an rvalue\");");
    }
    if (is_typed_forward(value)) {
        add("static_assert(std::is_convertible_v<CPP2_TYPEOF(" + name + "), std::add_const_t<" +
            render_cpp1_type(value.type) +
            ">&>, \"a 'forward' parameter takes a value convertible to its type\");");
    }
    return result;
}

auto render_range_parameter(const parameter& value) -> std::string {
    const auto deduced = value.type.is_wildcard() || is_typed_forward(value);
    auto type = !deduced ? render_cpp1_type(value.type)
        : value.passing == passing_style::forward ? std::string{"auto"}
        : render_deduced_type(value.type);
    // A function type, as for a function's parameter: a `copy` one is declared
    // by value, and a qualified one names it as one type name.
    if (!deduced && value.type.core().is_function()) {
        if (value.passing == passing_style::copy) {
            return std::string{parameter_unused_prefix(value)} +
                render_cpp1_type_declaration(value.type, render_parameter_name(value, 1));
        }
        type = "std::type_identity_t<" + type + ">";
    }
    if (value.passing == passing_style::in && !has_deduced_type(value.type)) {
        return std::string{parameter_unused_prefix(value)} + "cpp2::impl::in<" + type + "> " +
            render_parameter_name(value, 1);
    }
    auto qualifier = std::string_view{};
    switch (value.passing) {
    case passing_style::in:
    case passing_style::in_ref: qualifier = " const&"; break;
    case passing_style::copy: break;
    case passing_style::inout:
    case passing_style::out: qualifier = "&"; break;
    case passing_style::move:
    case passing_style::forward: qualifier = "&&"; break;
    }
    return std::string{parameter_unused_prefix(value)} + type + std::string{qualifier} + " " +
        render_parameter_name(value, 1);
}

auto render_catch_parameter(const parameter& value) -> std::string {
    if (value.name == "_" && value.type.is_wildcard()) return "...";
    auto type = value.type.is_wildcard() ? std::string{"auto"} :
        render_cpp1_type(value.type);
    if (value.passing == passing_style::in && !value.type.is_wildcard()) {
        type = "cpp2::impl::in<" + type + ">";
    }
    else if (value.passing == passing_style::in_ref) {
        type += " const&";
    }
    else if (value.passing == passing_style::inout || value.passing == passing_style::out) {
        type += "&";
    }
    else if (value.passing == passing_style::move || value.passing == passing_style::forward) {
        type += "&&";
    }
    return value.name == "_" ? type : type + " " + render_name(value.name);
}

struct loop_context final {
    bool wraps_next = false;
    std::string break_flag;
};

// The definite last uses in `text`.
auto last_uses_in(const lowering_options& options, const text_key& text)
    -> const std::vector<last_use>* {
    if (options.that_last_uses != nullptr) {
        if (const auto found = options.that_last_uses->find(text);
            found != options.that_last_uses->end()) {
            return &found->second;
        }
    }
    return options.plan == nullptr ? nullptr : options.plan->last_uses_in(text);
}

// Options for rendering `text`, whose definite last uses become rvalues.
auto text_options(const lowering_options& options, const text_key& text)
    -> cpp1_expression_options {
    auto result = cpp1_expression_options{options};
    result.last_uses = last_uses_in(options, text);
    return result;
}

// Options for rendering the text of the expression statement `value`, whose
// assignments construct the deferred locals the safety analysis recorded for it.
auto statement_text_options(const lowering_options& options, const statement& value)
    -> cpp1_expression_options {
    auto result = text_options(options, statement_key(value));
    if (options.plan != nullptr) result.constructions = options.plan->constructions_in(value.id);
    return result;
}

// A range list `(a, b)` iterates the list `{ a, b }`.
auto render_range(const parsed_expression& range, cpp1_expression_options options)
    -> std::string {
    const auto rendered = render_cpp1_expression(range, options);
    if (!is_list_expression(range)) return rendered;
    return "{ " + rendered.substr(1, rendered.size() - 2) + " }";
}

// A loop over a list whose every element is a pack expansion, `(xs...)`, which
// may be empty, where `{ }` deduces no element type, runs only when it is not:
// `if constexpr (std::tuple_size_v<decltype(std::forward_as_tuple(xs...))> != 0)`
// before the loop; empty otherwise. `rendered` is the range as `render_range`
// renders it.
auto empty_pack_range_guard(const parsed_expression& range, std::string_view rendered)
    -> std::string {
    if (!is_list_expression(range)) return {};
    const auto& tree = range.tree();
    const auto& root = single_expression(tree);
    for (const auto& item : root.children) {
        if (item.last == item.first || tree.tokens[item.last - 1].text != "...") return {};
    }
    return "if constexpr (std::tuple_size_v<decltype(std::forward_as_tuple(" +
        std::string{rendered.substr(2, rendered.size() - 4)} + "))> != 0)";
}

// Options for text at `point`, where it is known.
auto options_at(lowering_options options, scope_point point) -> lowering_options {
    if (point.valid()) options.point = point;
    return options;
}

auto render_statements(const std::vector<std::unique_ptr<statement>>& statements,
                       line_text& output, int depth, lowering_options& expression_options,
                       const loop_context* loop = nullptr) -> void;

auto body_breaks_loop(const statement_list& body, std::string_view loop_label) -> bool;

auto breaks_loop(const statement& statement, std::string_view loop_label) -> bool {
    if (statement.kind == statement_kind::break_statement) {
        const auto& label = statement.as<statement::jump_form>().label;
        return label.empty() || loop_label.empty() || label == loop_label;
    }
    if (statement.is<statement::loop_form>()) return false;
    auto breaks = false;
    for_each_nested_list(statement, [&](const auto& nested) {
        breaks = breaks || body_breaks_loop(nested, loop_label);
    });
    return breaks;
}

auto body_breaks_loop(const std::vector<std::unique_ptr<statement>>& body,
                      std::string_view loop_label) -> bool {
    return std::any_of(body.begin(), body.end(), [&](const auto& statement) {
        return statement && breaks_loop(*statement, loop_label);
    });
}

// The Cpp1 name of a loop label. Cpp1 labels have function scope, so a loop
// whose label an earlier loop of the function has is numbered.
auto cpp1_label(std::string_view label, std::size_t instance) -> std::string {
    if (instance == 0) return std::string{label};
    return std::string{generated_name_prefix} + std::to_string(instance) + "_" +
        std::string{label};
}

// The Cpp1 name of a loop's labels, or "" when it needs none, since its
// jumps are Cpp1 `break` and `continue`.
auto cpp1_label(const statement::loop_form& form) -> std::string {
    return form.needs_labels ? cpp1_label(form.label, form.label_instance) : std::string{};
}

// The flag that a jump from a nested loop sets in the body of the loop with
// Cpp1 label `label`: 1 to break that loop, 2 to continue it. Each loop between
// is left with a Cpp1 `break`, so the jump is also a constant expression.
auto jump_flag(std::string_view label) -> std::string {
    if (label.starts_with(generated_name_prefix)) label.remove_prefix(generated_name_prefix.size());
    return std::string{generated_name_prefix} + "jump_" + std::string{label};
}

// The jumps from nested loops in `body`, by their target's Cpp1 label and
// whether they break, and the labels of the loops in `body` they may target.
struct nested_jumps final {
    std::vector<std::pair<std::string, bool>> jumps;
    std::vector<std::string> loops;
};

auto collect_jumps(const statement_list& body, nested_jumps& found) -> void {
    for (const auto& value : body) {
        if (!value) continue;
        if (const auto* jump = std::get_if<statement::jump_form>(&value->form);
            jump != nullptr && jump->crosses_loops) {
            found.jumps.emplace_back(cpp1_label(jump->label, jump->label_instance),
                                     value->kind == statement_kind::break_statement);
        }
        if (const auto* form = std::get_if<statement::loop_form>(&value->form)) {
            if (const auto label = cpp1_label(*form); !label.empty()) found.loops.push_back(label);
        }
        for_each_nested_list(*value, [&](const auto& nested) { collect_jumps(nested, found); });
    }
}

// The loops outside `loop` that a jump in its body leaves it for, by Cpp1
// label, with whether a jump breaks and whether one continues each, and
// whether a jump from a nested loop breaks `loop` itself.
struct jump_target final {
    std::string label;
    bool breaks = false;
    bool continues = false;
};

struct leaving_jumps final {
    std::vector<jump_target> targets;
    bool breaks_loop = false;
};

auto jumps_leaving(const statement::loop_form& loop) -> leaving_jumps {
    auto found = nested_jumps{};
    collect_jumps(loop.body, found);
    const auto own = cpp1_label(loop);
    auto result = leaving_jumps{};
    for (const auto& [label, breaks] : found.jumps) {
        if (label == own) {
            result.breaks_loop = result.breaks_loop || breaks;
        }
        else if (std::ranges::find(found.loops, label) == found.loops.end()) {
            auto target = std::ranges::find(result.targets, label, &jump_target::label);
            if (target == result.targets.end()) {
                result.targets.push_back({label});
                target = std::prev(result.targets.end());
            }
            (breaks ? target->breaks : target->continues) = true;
        }
    }
    return result;
}

// Leaves the innermost enclosing loop, whose context is `loop`.
auto leave_loop(const loop_context* loop) -> std::string {
    return loop != nullptr && loop->wraps_next ? loop->break_flag + " = true; continue;"
                                               : std::string{"break;"};
}

// Options for the body of the loop with Cpp1 label `label`, "" when no jump from
// a nested loop names it.
auto loop_body_options(lowering_options options, std::string_view label) -> lowering_options {
    options.loop_label = label;
    options.in_jump_target = options.in_jump_target || !label.empty();
    return options;
}

auto render_labeled_iteration(std::string_view label,
                              const std::vector<std::unique_ptr<statement>>& body,
                              line_text& output, int depth,
                              lowering_options& expression_options,
                              const loop_context* loop = nullptr) -> void {
    auto body_options = loop_body_options(expression_options, label);
    if (!label.empty()) {
        output += std::string(depth * 4, ' ') + "int " + jump_flag(label) + " = 0;\n";
    }
    render_statements(body, output, depth, body_options, loop);
}

// Places the next line of `output`, which `anchor` describes, on source line
// `line`: with newlines while that is ahead, else with a `#line`. A line that
// continues an output line stays there.
auto place_on_line(line_anchor& anchor, line_text& output, std::uint32_t line) -> void {
    if (line == 0 || !output.ends_with_newline()) return;
    const auto current = anchor.lines.at_end(output);
    if (line > current) output += std::string(line - current, '\n');
    else if (line < current) output.begin_line(line);
}

// The source line of `statement` if `output` is the function body that
// `options` keeps on its source lines, else 0. A generated statement, at a
// generated column or where its function begins, has no source line of its own:
// in a generated function it is on the function's line.
auto kept_line(const lowering_options& options, const line_text& output,
               const statement& statement) -> std::uint32_t {
    const auto* anchor = options.anchor;
    const auto begin = statement.span.begin;
    if (anchor == nullptr || anchor->output != &output) return 0;
    if (begin.column >= generated_column ||
        (begin.line == anchor->function.line && begin.column == anchor->function.column)) {
        return anchor->generated ? anchor->function.line : 0;
    }
    return begin.line;
}

// The line breaks between the first line of `statement` and that of its part
// `text`, which begins on a later line than the statement's rendering puts it.
auto breaks_before(const statement& statement, const parsed_expression& text) -> std::string {
    const auto begin = text.position_of(0);
    if (!begin || statement.span.begin.column >= generated_column ||
        begin->line <= statement.span.begin.line) {
        return {};
    }
    return std::string(begin->line - statement.span.begin.line, '\n');
}

// Places the next line of `output` on the source line of `statement`, or on
// `line` if given, if `statement` has a `kept_line`.
auto place_on_line(const lowering_options& options, line_text& output,
                   const statement& statement, std::optional<std::uint32_t> line = {})
    -> void {
    if (kept_line(options, output, statement) != 0) {
        place_on_line(*options.anchor, output, line.value_or(statement.span.begin.line));
    }
}

// Ends the output line that continues after a `}`, as `} else if` and
// `} while (c);` do, and begins one on source line `line`, if the line it
// continues maps to another source line. Returns whether it did.
auto continue_on_line(const lowering_options& options, line_text& output,
                      const statement& statement, std::uint32_t line) -> bool {
    auto* anchor = options.anchor;
    if (anchor == nullptr || anchor->output != &output || line == 0 ||
        statement.span.begin.column >= generated_column || line == anchor->lines.at_end(output)) {
        return false;
    }
    output += "\n";
    place_on_line(*anchor, output, line);
    return true;
}

// `if (flags && group.is_active() && !(condition) ) { group.report_violation(message); }`,
// with the last uses of the contract statement `source`, if any. A group that
// is not a name is evaluated once, after the flags, as `cpp2_group`. The check
// is in segments, each of which begins with a copy of the condition or with the
// report, for `append_on_line` to place on the contract's line.
auto render_contract_check(const statement::contract_form& form,
                           const lowering_options& expression_options,
                           const statement* source = nullptr) -> std::vector<std::string> {
    // A function's contracts have no last uses.
    const auto options = [&](text_key::part which, std::size_t index = 0) {
        auto result = cpp1_expression_options{expression_options};
        result.last_uses = source == nullptr ? nullptr
            : last_uses_in(expression_options, statement_key(*source, which, index));
        return result;
    };
    auto group = form.group.empty() || form.group == "_" || form.group == "default"
        ? std::string{"cpp2_default"} : form.group;
    auto bound_group = std::string{};
    static constexpr auto predefined = std::array<std::string_view, 5>{
        "cpp2_default", "bounds_safety", "null_safety", "type_safety", "testing"};
    // A predefined group's name, unless it names a declaration of the program.
    if (std::find(predefined.begin(), predefined.end(), group) != predefined.end() &&
        (form.group != group || expression_options.scopes == nullptr ||
         expression_options.scopes->lookup(group, expression_options.point) == nullptr)) {
        group = "cpp2::" + group;
    }
    else {
        // A group may be an expression, such as `pre<this>` or `assert<group*>`.
        constexpr auto name_characters = std::string_view{
            "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_:"};
        const auto is_name = group.find_first_not_of(name_characters) == std::string::npos;
        auto group_options = cpp1_expression_options{expression_options};
        group_options.last_uses = nullptr;
        group = render_cpp1_expression(group, group_options);
        // An operand of `.`: a name, or parenthesized.
        const auto parenthesized = [&] {
            if (group.front() != '(' || group.back() != ')') return false;
            auto depth = 0;
            for (auto index = std::size_t{0}; index + 1 < group.size(); ++index) {
                if (group[index] == '(') ++depth;
                else if (group[index] == ')' && --depth == 0) return false;
            }
            return true;
        };
        if (group.find_first_not_of(name_characters) != std::string::npos && !parenthesized()) {
            group = "(" + group + ")";
        }
        if (!is_name) {
            bound_group = group;
            group = "cpp2_group";
        }
    }
    // A flag that binds more loosely than `&&`, `a || b`, is parenthesized.
    auto condition = std::string{};
    for (auto index = std::size_t{0}; index < form.flags.size(); ++index) {
        const auto& tree = form.flags[index].tree();
        const auto& root = single_expression(tree);
        const auto loose = root.kind == expression_kind::conditional ||
            root.kind == expression_kind::assignment ||
            (root.kind == expression_kind::binary && root.children.size() > 1 &&
             tree.tokens[root.children.front().last].text == "||");
        const auto flag = render_cpp1_expression(form.flags[index],
                                                 options(text_key::part::flag, index));
        condition += (loose ? "(" + flag + ")" : flag) + " && ";
    }
    const auto message = form.message.empty() ? std::string{"\"\""}
        : "CPP2_CONTRACT_MSG(" + render_cpp1_expression(form.message,
              options(text_key::part::message)) + ")";
    const auto checked = render_cpp1_expression(form.condition, options(text_key::part::condition));
    auto check = "if (" + (bound_group.empty() ? condition : std::string{}) + group +
        ".is_active() && !(" + checked + ") ) { ";
    auto report = group + ".report_violation(" + message + "); }";
    if (!bound_group.empty()) {
        check = "{ auto&& cpp2_group = " + bound_group + "; " + check;
        report += " }";
        if (!condition.empty()) {
            check = "if (" + condition.substr(0, condition.size() - 4) + ") " + check;
        }
    }
    // A constant evaluation cannot read the group, so it checks the condition
    // and fails to be a constant expression on a violation.
    if (!expression_options.constant_evaluable) return {check, report};
    return {"if (std::is_constant_evaluated()) { if (" + condition + "!(" + checked +
                ") ) { cpp2::contract_violation_in_constant_evaluation(); } } else ",
            check, report};
}

// Appends `segments` to `output`, which `anchor` describes, and begins each
// segment after the first on source line `line`, unless 0, with a line break
// and a `#line` where the text before it ends on another line.
auto append_on_line(line_anchor* anchor, line_text& output,
                    const std::vector<std::string>& segments, std::uint32_t line) -> void {
    for (auto index = std::size_t{0}; index < segments.size(); ++index) {
        if (index > 0 && line != 0 && anchor != nullptr && anchor->output == &output &&
            anchor->lines.at_end(output) != line) {
            output += "\n";
            output.begin_line(line);
        }
        output += segments[index];
    }
}

auto has_postconditions(const ir_declaration& declaration) -> bool {
    return std::any_of(declaration.contracts.begin(), declaration.contracts.end(),
        [](const auto& contract) { return contract.is_post && contract.group != "unevaluated"; });
}

auto add_mentioned_names(const expression_text& text, std::vector<std::string>& names) -> void {
    for (const auto& token : text.tokens) {
        if (token.kind == expression_token_kind::identifier) names.push_back(token.text);
        if (token.kind != expression_token_kind::string) continue;
        for (const auto& nested : interpolated_expressions(token.text)) {
            add_mentioned_names(parse_expression_text(nested), names);
        }
    }
}

// Adds the names that the texts of `statements` mention to `names`.
auto add_mentioned_names(const statement_list& statements, std::vector<std::string>& names)
    -> void {
    for (const auto& value : statements) {
        std::visit([&](const auto& form) {
            using form_type = std::remove_cvref_t<decltype(form)>;
            if constexpr (std::is_same_v<form_type, statement::expression_form> ||
                          std::is_same_v<form_type, statement::declaration_form>) {
                add_mentioned_names(form.text.tree(), names);
            }
            else if constexpr (std::is_same_v<form_type, statement::destructuring_form>) {
                add_mentioned_names(form.initializer.tree(), names);
            }
            else if constexpr (std::is_same_v<form_type, statement::block_form>) {
                for (const auto& parameter : form.parameters) {
                    add_mentioned_names(parameter.initializer.tree(), names);
                }
            }
            else if constexpr (std::is_same_v<form_type, statement::if_form>) {
                add_mentioned_names(form.condition.tree(), names);
            }
            else if constexpr (std::is_same_v<form_type, statement::loop_form>) {
                add_mentioned_names(form.condition.tree(), names);
                add_mentioned_names(form.next.tree(), names);
            }
            else if constexpr (std::is_same_v<form_type, statement::contract_form>) {
                add_mentioned_names(parse_expression_text(form.group), names);
                add_mentioned_names(form.condition.tree(), names);
                add_mentioned_names(form.message.tree(), names);
                for (const auto& flag : form.flags) add_mentioned_names(flag.tree(), names);
            }
        }, value->form);
        for_each_nested_list(*value, [&](const statement_list& nested) {
            add_mentioned_names(nested, names);
        });
    }
}

// The name that `return name;` or `return (name);` returns, or empty.
auto returned_name(const parsed_expression& text) -> std::string_view {
    const auto& tree = text.tree();
    const auto* value = whole_expression(tree);
    return value != nullptr && is_single_name(*value) &&
            tree.tokens[value->first].kind == expression_token_kind::identifier
        ? std::string_view{tree.tokens[value->first].text} : std::string_view{};
}

// For a returned text that lowering must check (`initialization_plan::value_returns`),
// a `static_assert` that its lowered `value` is not a reference, which the
// deduced return type would return; in a reference return, that `value` is
// not a prvalue, a temporary; otherwise empty.
auto value_return_check(const lowering_options& options, const text_key& key,
                        const std::string& value) -> std::string {
    if (options.reference_return) {
        return "static_assert(std::is_reference_v<decltype((" + value + "))>, \"" +
            std::string{forward_temporary_message} + "\"); ";
    }
    if (options.plan == nullptr || !options.plan->value_returns.contains(key)) return {};
    return "static_assert(!std::is_reference_v<decltype(" + value + ")>, \"" +
        std::string{forward_return_message} + "\"); ";
}

// The guard that runs a function's postconditions on successful return.
auto postcondition_guard(const ir_declaration& declaration) -> std::string {
    return has_postconditions(declaration)
        ? "    cpp2::finally_presuccess cpp2_finally_presuccess;\n" : "";
}

// The name a capture declares: `..._0` for one of an unexpanded parameter
// pack, as `xs$...`, which is a pack itself.
auto capture_name(const auto& capture, const lowering_options& options) -> std::string {
    auto pack = false;
    if (options.scopes != nullptr) {
        for_each_mention(capture.expression.tree(), [&](const mention& value) {
            const auto* entry = options.scopes->lookup(value.name(), options.point);
            pack = pack || (!value.expanded && !value.compile_time && entry != nullptr &&
                            entry->declared_parameter != nullptr &&
                            entry->declared_parameter->is_variadic);
        });
    }
    return (pack ? "..." : "") + capture.name;
}

// A precondition check, or a postcondition check registered to run on
// successful return, with its `$` captures taken where registered, in the
// segments of `render_contract_check`.
auto render_function_contract(const function_contract& contract,
                              const lowering_options& expression_options)
    -> std::vector<std::string> {
    // A capture of the contract hides one of an enclosing function expression.
    auto check_options = expression_options;
    auto& integers = check_options.integer_captures;
    for (const auto& capture : contract.captures) {
        std::erase(integers, capture.name);
        if (expression_options.check_arithmetic &&
            is_known_integer(capture.expression, expression_options)) {
            integers.push_back(capture.name);
        }
    }
    auto check = render_contract_check(contract, check_options);
    if (!contract.is_post) {
        check.front().insert(0, "    ");
        check.back() += "\n";
        return check;
    }
    auto captures = std::string{"&"};
    for (const auto& capture : contract.captures) {
        captures += ", " + capture_name(capture, expression_options) + " = " +
            render_cpp1_expression(capture.expression, expression_options);
    }
    check.front().insert(0, "    cpp2_finally_presuccess.add([" + captures + "]{");
    check.back() += "} );\n";
    return check;
}

// A function's evaluated preconditions (`post` false) or postconditions.
auto function_contracts(const ir_declaration& declaration, bool post) {
    auto result = std::vector<const function_contract*>{};
    for (const auto& contract : declaration.contracts) {
        if (contract.group != "unevaluated" && contract.is_post == post) {
            result.push_back(&contract);
        }
    }
    return result;
}

// Appends the checks of `declaration`'s evaluated preconditions (`post` false)
// or postconditions to `body`, each on the line of its `pre` or `post` (see
// `own_line`).
auto own_line(const ir_declaration& declaration, source_position position) -> std::uint32_t;
auto add_function_contracts(const ir_declaration& declaration, bool post, line_anchor& anchor,
                            line_text& body, const lowering_options& expression_options)
    -> void {
    for (const auto* contract : function_contracts(declaration, post)) {
        const auto line = own_line(declaration, contract->begin);
        if (line != 0) place_on_line(anchor, body, line);
        append_on_line(&anchor, body, render_function_contract(*contract, expression_options),
                       line);
    }
}

auto render_statement_text(const statement& statement, line_text& output, int depth,
                           lowering_options& expression_options,
                           const loop_context* loop) -> void;

auto render_statement(const statement& statement, line_text& output, int depth,
                      lowering_options& expression_options,
                      const loop_context* loop = nullptr) -> void {
    place_on_line(expression_options, output, statement);
    const auto loop_label = expression_options.loop_label;
    const auto in_jump_target = expression_options.in_jump_target;
    render_statement_text(statement, output, depth, expression_options, loop);
    // After a loop that a jump from it leaves, the enclosing loop is left or
    // continued as the jump's flag says.
    const auto* form = std::get_if<statement::loop_form>(&statement.form);
    if (form == nullptr || !in_jump_target) return;
    const auto indent = std::string(depth * 4, ' ');
    for (const auto& target : jumps_leaving(*form).targets) {
        const auto flag = jump_flag(target.label);
        if (target.label != loop_label) {
            output += indent + "if (" + flag + " != 0) { " + leave_loop(loop) + " }\n";
            continue;
        }
        output += indent;
        if (target.breaks) output += "if (" + flag + " == 1) { " + leave_loop(loop) + " }";
        if (target.breaks && target.continues) output += " ";
        if (target.continues) output += "if (" + flag + " == 2) continue;";
        output += "\n";
    }
}

// The hoisted statements of the `?` operators rendered so far, taken, as one
// line; see `try_hoisting`.
auto take_try_hoists(const cpp1_expression_options& options) -> std::string {
    auto result = std::string{};
    if (options.try_hoists == nullptr) return result;
    for (const auto& hoisted : options.try_hoists->statements) result += hoisted + " ";
    options.try_hoists->statements.clear();
    return result;
}

// A suffix naming the generated locals of `statement` uniquely.
auto generated_suffix(const statement& statement) -> std::string {
    return std::to_string(statement.span.begin.line) + "_" +
        std::to_string(statement.span.begin.column);
}

// Whether a condition holds a pattern test (experiment `condition-bindings`),
// which may bind no names, as in `v is T(_)`.
auto has_pattern_test(const expression& node) -> bool {
    return node.kind == expression_kind::pattern_test ||
        std::ranges::any_of(node.children, [](const expression& child) {
            return has_pattern_test(child);
        });
}

auto has_pattern_test(const parsed_expression& condition) -> bool {
    return !condition.empty() && has_pattern_test(condition.tree().root);
}

// Begins the text of `operand` of `condition`, indented by `indent`: after the
// operand before it, whose source line is `line`, when it is on that line too,
// else on a line of its own at its source line.
auto begin_condition_operand(const lowering_options& options, line_text& output,
                             const statement& statement, const parsed_expression& condition,
                             const cpp1_condition_operand& operand, std::uint32_t& line,
                             const std::string& indent) -> void {
    const auto begin = condition.position_of(operand.first);
    const auto operand_line = begin ? begin->line : 0;
    if (!output.ends_with_newline()) {
        if (operand_line == line) {
            output += " ";
            return;
        }
        output += "\n";
    }
    place_on_line(options, output, statement, operand_line);
    output += indent;
    line = operand_line;
}

// An `if` whose condition binds (experiment `condition-bindings`): a nested
// `if` for each pattern test and each run of other operands, and with an
// `else`, a flag that the body sets. A body that ends with `return`, `break` or
// `continue` needs no flag: the `else` body follows the nested `if`s, so the Cpp1
// compiler sees when both end.
auto render_bound_if(const statement& statement, const cpp1_expression_options& condition_options,
                     line_text& output, int depth, lowering_options& expression_options,
                     const loop_context* loop) -> void {
    const auto& form = statement.as<statement::if_form>();
    const auto indent = [](int level) { return std::string(level * 4, ' '); };
    const auto suffix = generated_suffix(statement);
    const auto flag = std::string{generated_name_prefix} + "matched_" + suffix;
    const auto operands = render_cpp1_condition(
        form.condition, condition_options,
        std::string{generated_name_prefix} + "subject_" + suffix + "_");
    const auto has_else = !form.else_body.empty();
    const auto body_jumps = !form.body.empty() &&
        (form.body.back()->kind == statement_kind::return_statement ||
         form.body.back()->kind == statement_kind::break_statement ||
         form.body.back()->kind == statement_kind::continue_statement);
    const auto flagged = has_else && !body_jumps;
    // An else-if continues the enclosing `} else ` line. The temporaries a
    // subject refers into live in the wrapping block.
    const auto wrap = has_else || form.is_else_if ||
        std::ranges::any_of(operands, [](const auto& operand) { return !operand.roots.empty(); });
    if (wrap) output += (form.is_else_if ? std::string{} : indent(depth)) + "{\n";
    const auto base = wrap ? depth + 1 : depth;
    if (flagged) output += indent(base) + "bool " + flag + " = false;\n";
    auto level = base;
    auto line = std::uint32_t{0};
    auto pending = std::string{};
    const cpp1_condition_operand* pending_first = nullptr;
    const auto flush = [&] {
        if (pending.empty()) return;
        begin_condition_operand(expression_options, output, statement, form.condition,
                                *pending_first, line, indent(level++));
        output += "if (" + pending + ") {";
        pending.clear();
    };
    for (const auto& operand : operands) {
        if (operand.subject.empty()) {
            if (pending.empty()) pending_first = &operand;
            pending += (pending.empty() ? "" : " && ") + operand.test;
            continue;
        }
        flush();
        const auto name = std::string{generated_name_prefix} + "subject_" + suffix + "_" +
            std::to_string(&operand - operands.data());
        begin_condition_operand(expression_options, output, statement, form.condition, operand,
                                line, indent(level++));
        output += operand.roots + "if (auto&& " + name + " = " + operand.subject + "; " +
            operand.test + ") {";
        if (!operand.guards.empty()) {
            ++level;
            for (const auto& guard : operand.guards) output += " if constexpr (" + guard + ")";
            output += " {";
        }
        output += " " + operand.bindings;
    }
    flush();
    output += "\n";
    if (flagged) output += indent(level) + flag + " = true;\n";
    auto then_options = expression_options;
    for (const auto& nested : form.body) {
        render_statement(*nested, output, level, then_options, loop);
    }
    while (level > base) output += indent(--level) + "}\n";
    if (has_else) {
        output += indent(base) + (flagged ? "if (!" + flag + ") {\n" : std::string{"{\n"});
        auto else_options = expression_options;
        for (const auto& nested : form.else_body) {
            const auto else_if = nested->is<statement::if_form>() &&
                nested->as<statement::if_form>().is_else_if;
            if (else_if) output += indent(base + 1);
            render_statement(*nested, output, base + 1, else_options, loop);
        }
        output += indent(base) + "}\n";
    }
    if (wrap) output += indent(depth) + "}\n";
}

// A `while` whose condition binds (experiment `condition-bindings`): a
// `for (;; next)` whose body tests each operand in turn, leaving the loop
// when one fails, and declares the bindings of each pattern test.
auto render_bound_while(const statement& statement,
                        const cpp1_expression_options& condition_options,
                        const std::string& next, line_text& output, int depth,
                        lowering_options& expression_options) -> void {
    const auto& form = statement.as<statement::loop_form>();
    const auto prefix = std::string{generated_name_prefix} + "subject_" +
        generated_suffix(statement) + "_";
    const auto operands = render_cpp1_condition(form.condition, condition_options, prefix);
    if (next.empty()) {
        output += std::string(depth * 4, ' ') + "while (true) {\n";
    }
    else {
        // The next clause is on its line.
        const auto begin = form.next.position_of(0);
        output += std::string(depth * 4, ' ') + "for (;;";
        output += continue_on_line(expression_options, output, statement,
                                   begin ? begin->line : 0)
            ? std::string((depth + 1) * 4, ' ') : std::string{" "};
        output += next + ") {\n";
    }
    auto level = depth + 1;
    const auto indent = [&] { return std::string(level * 4, ' '); };
    auto line = std::uint32_t{0};
    for (const auto& operand : operands) {
        begin_condition_operand(expression_options, output, statement, form.condition, operand,
                                line, indent());
        if (!operand.subject.empty()) {
            output += operand.roots + "auto&& " + prefix +
                std::to_string(&operand - operands.data()) +
                " = " + operand.subject + "; ";
        }
        output += "if (!(" + operand.test + ")) break;";
        if (!operand.guards.empty()) {
            for (const auto& guard : operand.guards) {
                output += " if constexpr (!(" + guard + ")) break; else";
            }
            output += " {";
            ++level;
        }
        if (!operand.bindings.empty()) output += " " + operand.bindings;
    }
    output += "\n";
    auto loop_options = expression_options;
    render_labeled_iteration(cpp1_label(form), form.body, output, level, loop_options);
    while (level > depth) {
        --level;
        output += indent() + "}\n";
    }
}

// A let-else declaration (experiment `let-else`): the value held in a
// reference and tested on its line, the `else` block run unless it is a `T`,
// then `declared`, the names, as references to `value as T`, on the
// statement's line.
auto render_let_else(const statement& statement, const parsed_expression& initializer,
                     const statement_list& else_body, const std::string& declared,
                     const cpp1_expression_options& initializer_options, line_text& output,
                     int depth, lowering_options& expression_options,
                     const loop_context* loop) -> void {
    const auto indent = std::string(depth * 4, ' ');
    const auto name = std::string{generated_name_prefix} + "let_" + generated_suffix(statement);
    const auto parts = render_cpp1_let_else(initializer, initializer_options, name);
    output += indent + take_try_hoists(initializer_options) + parts.roots + "auto&& " + name +
        " = " +
        breaks_before(statement, initializer) + parts.subject + "; if (!" + parts.test + ") {\n";
    auto else_options = expression_options;
    for (const auto& nested : else_body) {
        render_statement(*nested, output, depth + 1, else_options, loop);
    }
    output += indent + "}\n";
    place_on_line(expression_options, output, statement);
    output += indent + declared + " = " + parts.bindings + ";\n";
}

auto render_statement_text(const statement& statement, line_text& output, int depth,
                           lowering_options& expression_options,
                           const loop_context* loop) -> void {
    auto indent = std::string(depth * 4, ' ');
    if (expression_options.scopes != nullptr) {
        expression_options = options_at(expression_options, expression_options.scopes->at(statement));
    }
    const auto text_options_for = [&](text_key::part which) {
        return text_options(expression_options, statement_key(statement, which));
    };
    // `?` operands hoist statements before this one, on its line.
    auto begin = output.tail().size();
    switch (statement.kind) {
    case statement_kind::using_declaration: {
        const auto& name = statement.as<statement::using_form>().name;
        output += indent + render_using(name) + "\n";
        break;
    }
    case statement_kind::declaration_statement: {
        const auto& form = statement.as<statement::declaration_form>();
        if (form.declaration) {
            const auto& data = *form.declaration;
            if (data.kind == declaration_kind::namespace_node && data.is_alias) {
                output += indent + "namespace " + render_name(data.name) + " = " +
                    render_qualified_name(data.alias) +
                    ";\n";
                break;
            }
            if (data.kind == declaration_kind::type && data.is_alias) {
                output += indent + render_template_parameters(data.template_parameters) +
                    "using " + render_name(data.name) + " = " +
                    render_cpp1_type(with_declared_types(parse_dependent_type(data.alias,
                        expression_options.scopes, expression_options.point, {},
                        alias_type_options(expression_options)), expression_options)) +
                    ";\n";
                break;
            }
            if (form.is_let_else) {
                render_let_else(statement, data.initializer, form.else_body,
                                "auto&& " + render_name(data.name),
                                text_options_for(text_key::part::initializer), output, depth,
                                expression_options, loop);
                break;
            }
            // A local named `_` is never used.
            output += indent + (data.name == "_" ? std::string{"[[maybe_unused]] "} : std::string{}) +
                (data.is_static ? std::string{"static "} : std::string{}) +
                (data.is_alias ? std::string{"constexpr "} : std::string{});
            const auto name = render_object_name(data.name, statement.span.begin);
            const auto declared =
                with_declared_types(data.type, expression_options);
            const auto written = with_body_expressions(declared, expression_options);
            if (!data.is_alias && data.initializer.empty()) {
                const auto type = declared.is_wildcard() ? std::string{"auto"} :
                    render_cpp1_type(written);
                output += "cpp2::impl::deferred_init<" + type + "> " + name;
            }
            else if (data.type.is_wildcard()) {
                output += render_deduced_type(data.type) + " " + name;
            }
            else {
                output += render_cpp1_type_declaration(written, name);
            }
            if (!data.is_alias && data.initializer.empty()) {
                expression_options.wrapped_parameters.push_back({
                    data.name,
                    declared.is_wildcard() ? "auto" : render_cpp1_type(written),
                    false,
                    expression_options.scopes == nullptr ? nullptr
                        : expression_options.scopes->declared_by(statement)});
            }
            if (!data.initializer.empty()) {
                output += " " + breaks_before(statement, data.initializer) +
                    render_declared_initializer(data.initializer,
                                                data.type.is_wildcard() ? data.type : declared,
                                                text_options_for(text_key::part::initializer));
            }
            output += ";";
            if (const auto assertion = deduced_constraint_assertion(data.type, name);
                !assertion.empty() && !data.initializer.empty()) {
                output += " " + assertion;
            }
            if (expression_options.plan != nullptr &&
                expression_options.plan->reference_results.contains(
                    statement_key(statement, text_key::part::initializer))) {
                // The call is rendered again, unevaluated, hoisting no `?`.
                auto call_options = text_options_for(text_key::part::initializer);
                call_options.try_hoists = nullptr;
                output += " static_assert(std::is_reference_v<decltype(" +
                    render_cpp1_expression(data.initializer, call_options) + ")>, \"" +
                    std::string{forward_temporary_message} + "\");";
            }
            output += "\n";
        }
        else {
            output += indent + render_cpp1_expression(form.text,
                text_options_for(text_key::part::text)) + "\n";
        }
        break;
    }
    case statement_kind::destructuring_statement: {
        // `_` binds a generated name, unique by its source position.
        const auto& form = statement.as<statement::destructuring_form>();
        auto names = std::string{};
        auto unused = false;
        for (const auto& binding : form.bindings) {
            if (!names.empty()) names += ", ";
            if (binding.name == "_") {
                unused = true;
                names += std::string{generated_name_prefix} + "unused_" +
                    std::to_string(binding.span.begin.line) + "_" +
                    std::to_string(binding.span.begin.column);
            }
            else names += render_name(binding.name);
        }
        if (form.is_let_else) {
            render_let_else(statement, form.initializer, form.else_body,
                            (unused ? "[[maybe_unused]] " : "") + std::string{"auto&& ["} +
                                names + "]",
                            text_options_for(text_key::part::initializer), output, depth,
                            expression_options, loop);
            break;
        }
        output += indent + (unused ? "[[maybe_unused]] " : "") + "auto [" + names + "] = " +
            render_cpp1_expression(form.initializer,
                                   text_options_for(text_key::part::initializer)) +
            ";\n";
        break;
    }
    case statement_kind::expression: {
        const auto& form = statement.as<statement::expression_form>();
        auto text = render_cpp1_expression(form.text,
            statement_text_options(expression_options, statement));
        if (!text.empty() && text.back() != ';') text += ';';
        output += indent + text + "\n";
        break;
    }
    case statement_kind::discard_statement:
        output += indent + "static_cast<void>(" +
            breaks_before(statement, statement.as<statement::expression_form>().text) +
            render_cpp1_expression(statement.as<statement::expression_form>().text,
                text_options_for(text_key::part::text)) +
            ");\n";
        break;
    case statement_kind::block: {
        const auto& form = statement.as<statement::block_form>();
        output += indent + "{\n";
        auto block_options = expression_options;
        for (auto index = std::size_t{0}; index < form.parameters.size(); ++index) {
            const auto& parameter = form.parameters[index];
            // `(x: T = (args))` constructs a new object, which can deduce T's
            // template arguments; `cpp2::impl::in<T>` could not. A `move` or
            // `forward` one holds the new object, as a `copy` one does.
            const auto point = block_options.scopes == nullptr ? scope_point{}
                : block_options.scopes->at(parameter);
            auto value = parameter.value;
            value.type = with_body_expressions(
                with_declared_types(std::move(value.type), options_at(block_options, point)),
                options_at(block_options, point));
            const auto constructs = constructs_from_list(parameter);
            const auto declarator = constructs
                ? std::string{parameter_unused_prefix(value)} + render_cpp1_type(value.type) +
                    (value.passing == passing_style::in ? " const " : " ") +
                    render_parameter_name(value, 1)
                : render_range_parameter(value);
            place_on_line(expression_options, output, statement, value.name_span.begin.line);
            // A deduced, constructed or `copy` parameter is an object declared
            // from its initializer; any other binds a reference or `in<T>`.
            auto initializer_options = text_options(options_at(block_options, point),
                statement_key(statement, text_key::part::parameter, index));
            // A parameter that binds a reference holds the temporaries its
            // value refers into, declared before it.
            auto roots = std::string{};
            if (!constructs && value.passing != passing_style::copy) {
                initializer_options.held_roots = &roots;
                initializer_options.held_roots_name = std::string{generated_name_prefix} +
                    "parameter_" + generated_suffix(statement) + "_" + std::to_string(index);
            }
            const auto deduced = !constructs && (value.type.is_wildcard() || is_typed_forward(value));
            auto initializer = deduced || constructs || value.passing == passing_style::copy
                ? render_declared_initializer(parameter.initializer,
                                              deduced ? type_id{} : value.type, initializer_options)
                : render_object_initializer(parameter.initializer, initializer_options);
            if (initializer.starts_with('=')) initializer.insert(0, " ");
            output += indent + "    " + roots + declarator + initializer + ";";
            if (const auto assertion = constructs ? std::string{} : statement_parameter_assertions(value);
                !assertion.empty()) {
                output += " " + assertion;
            }
            output += "\n";
        }
        for (const auto& nested : form.body) {
            render_statement(*nested, output, depth + 1, block_options, loop);
        }
        output += indent + "}\n";
        break;
    }
    case statement_kind::unsafe_block: {
        // The body is rendered without the runtime checks the options enable.
        const auto& form = statement.as<statement::block_form>();
        output += indent + "{ // unsafe\n";
        auto block_options = expression_options;
        disable_runtime_checks(block_options);
        const auto unchecked = runtime_checks_scope{{false, false, false, false, false}};
        for (const auto& nested : form.body) {
            render_statement(*nested, output, depth + 1, block_options, loop);
        }
        output += indent + "}\n";
        break;
    }
    case statement_kind::defer_statement: {
        // A scope guard runs the body when the enclosing block exits.
        const auto& form = statement.as<statement::block_form>();
        output += indent + "auto " + std::string{generated_name_prefix} + "defer_" +
            std::to_string(statement.span.begin.line) + "_" +
            std::to_string(statement.span.begin.column) + " = cpp2::finally([&]{\n";
        auto body_options = expression_options;
        for (const auto& nested : form.body) {
            render_statement(*nested, output, depth + 1, body_options);
        }
        output += indent + "});\n";
        add_mentioned_names(form.body, expression_options.deferred_names);
        break;
    }
    case statement_kind::try_statement: {
        const auto& form = statement.as<statement::block_form>();
        output += indent + "try {\n";
        auto try_options = expression_options;
        for (const auto& nested : form.body) {
            render_statement(*nested, output, depth + 1, try_options, loop);
        }
        output += indent + "}";
        for (const auto& handler : form.handlers) {
            auto caught = handler.caught;
            caught.type = with_body_expressions(std::move(caught.type), expression_options);
            output += (continue_on_line(expression_options, output, statement,
                                        handler.caught.name_span.begin.line)
                           ? indent + "catch (" : std::string{" catch ("}) +
                render_catch_parameter(caught) + ") {\n";
            auto handler_options = expression_options;
            for (const auto& nested : handler.body) {
                render_statement(*nested, output, depth + 1, handler_options, loop);
            }
            output += indent + "}";
        }
        output += "\n";
        break;
    }
    case statement_kind::if_statement: {
        const auto& form = statement.as<statement::if_form>();
        if (has_pattern_test(form.condition)) {
            render_bound_if(statement, text_options_for(text_key::part::condition), output,
                            depth, expression_options, loop);
            break;
        }
        const auto condition = render_cpp1_expression(form.condition,
                                                      text_options_for(text_key::part::condition));
        auto compact = condition;
        std::erase_if(compact, [](char value) { return value == ' '; });
        // An else-if continues the enclosing `} else ` line. `if consteval` and
        // `if !consteval` take no parentheses, and their else is a compound
        // statement.
        const auto is_consteval = compact == "consteval" || compact == "!consteval";
        output += (form.is_else_if ? std::string{} : indent) + "if " +
            (form.is_constexpr ? "constexpr " : "") +
            (is_consteval ? compact
                          : "(" + breaks_before(statement, form.condition) + condition + ")") +
            " {\n";
        auto then_options = expression_options;
        for (const auto& nested : form.body) {
            render_statement(*nested, output, depth + 1, then_options, loop);
        }
        if (form.else_body.empty()) {
            output += indent + "}\n";
        }
        else {
            auto else_options = expression_options;
            const auto& first = *form.else_body.front();
            if (first.is<statement::if_form>() && first.as<statement::if_form>().is_else_if) {
                // After `if consteval`, the else-if begins the line after `} else {`.
                if (is_consteval) {
                    output += indent + "} else {\n";
                    place_on_line(expression_options, output, first);
                    output += indent + "    ";
                }
                else {
                    output += indent + "}";
                    output += continue_on_line(expression_options, output, first,
                                               first.span.begin.line)
                        ? indent + "else " : std::string{" else "};
                }
                render_statement(first, output, depth + is_consteval, else_options, loop);
                if (is_consteval) output += indent + "}\n";
            }
            else {
                output += indent + "} else {\n";
                for (const auto& nested : form.else_body) {
                    render_statement(*nested, output, depth + 1, else_options, loop);
                }
                output += indent + "}\n";
            }
        }
        break;
    }
    case statement_kind::while_statement: {
        const auto& form = statement.as<statement::loop_form>();
        const auto condition = render_cpp1_expression(form.condition,
                                                      text_options_for(text_key::part::condition));
        const auto next = next_expression(
            render_next_items(form.next, text_options_for(text_key::part::next)));
        auto loop_options = expression_options;
        if (has_pattern_test(form.condition)) {
            render_bound_while(statement, text_options_for(text_key::part::condition), next,
                               output, depth, expression_options);
        }
        else if (form.next.empty()) {
            output += indent + "while (" + breaks_before(statement, form.condition) +
                condition + ") {\n";
            render_labeled_iteration(cpp1_label(form), form.body, output, depth + 1, loop_options);
            output += indent + "}\n";
        }
        else {
            // The next clause follows the condition, on its line.
            const auto begin = form.next.position_of(0);
            output += indent + "for (; " + condition + ";";
            output += continue_on_line(expression_options, output, statement,
                                       begin ? begin->line : 0)
                ? indent + "    " : std::string{" "};
            output += next + ") {\n";
            render_labeled_iteration(cpp1_label(form), form.body, output, depth + 1, loop_options);
            output += indent + "}\n";
        }
        break;
    }
    case statement_kind::do_statement: {
        const auto& form = statement.as<statement::loop_form>();
        auto condition = render_cpp1_expression(form.condition,
                                                text_options_for(text_key::part::condition));
        const auto next = next_statements(
            render_next_items(form.next, text_options_for(text_key::part::next)));
        auto loop_options = expression_options;
        while (!condition.empty() && (condition.back() == ';' ||
               std::isspace(static_cast<unsigned char>(condition.back())))) {
            condition.pop_back();
        }
        // The next clause and the condition follow the `}`, on their lines.
        const auto continues = [&](const parsed_expression& part, std::string_view more = "") {
            const auto begin = part.position_of(0);
            return continue_on_line(expression_options, output, statement,
                                    begin ? begin->line : 0)
                ? indent + std::string{more} : std::string{" "};
        };
        output += indent + "do {\n";
        render_labeled_iteration(cpp1_label(form), form.body, output, depth + 1, loop_options);
        output += indent + "}";
        if (form.next.empty()) {
            output += continues(form.condition) + "while (" + condition + ");\n";
        }
        else {
            output += continues(form.next) + "while ([&]{ " + next + "return true; }() &&";
            output += continues(form.condition, "    ") + condition + ");\n";
        }
        break;
    }
    case statement_kind::for_statement: {
        const auto& form = statement.as<statement::loop_form>();
        const auto condition = render_range(form.condition,
                                            text_options_for(text_key::part::condition));
        const auto empty_guard = empty_pack_range_guard(form.condition, condition);
        auto range_parameter = form.range_parameter;
        if (range_parameter) {
            range_parameter->type = with_body_expressions(
                with_declared_types(std::move(range_parameter->type), expression_options),
                expression_options);
        }
        const auto parameter = range_parameter ? render_range_parameter(*range_parameter)
                                               : std::string{"auto"};
        const auto assertion = form.range_parameter
            ? statement_parameter_assertions(*range_parameter) : std::string{};
        const auto nested_indent = std::string((depth + 1) * 4, ' ');
        const auto parameter_line = form.range_parameter
            ? form.range_parameter->name_span.begin.line : std::uint32_t{0};
        const auto next_items = render_next_items(form.next,
                                                  text_options_for(text_key::part::next));
        auto loop_options = expression_options;
        if (!form.next.empty()) {
            auto loop = loop_context{};
            const auto leaving = jumps_leaving(form);
            if (body_breaks_loop(form.body, form.label) || leaving.breaks_loop ||
                !leaving.targets.empty()) {
                loop = loop_context{true,
                    "__cpp2_for_break_" + std::to_string(statement.span.begin.line)};
            }
            // The next clause is outside the parameter's scope, so the parameter
            // is declared in the body, from the element.
            const auto element = std::string{generated_name_prefix} + "element_" +
                generated_suffix(statement);
            if (!empty_guard.empty()) output += indent + empty_guard + "\n";
            output += indent + "for (auto&& " + element + " : " + condition + ") {\n";
            if (loop.wraps_next) {
                output += nested_indent + "bool " + loop.break_flag + " = false;\n";
            }
            output += nested_indent + "do {\n";
            const auto body_indent = std::string((depth + 2) * 4, ' ');
            place_on_line(expression_options, output, statement, parameter_line);
            output += body_indent + parameter + " = CPP2_FORWARD(" + element + ");" +
                (assertion.empty() ? "" : " " + assertion) + "\n";
            // A `continue`, also from a nested loop, leaves the `do` and runs
            // the next clause.
            render_labeled_iteration(cpp1_label(form), form.body, output, depth + 2,
                                     loop_options, loop.wraps_next ? &loop : nullptr);
            output += nested_indent + "} while (false);\n";
            if (loop.wraps_next) {
                output += nested_indent + "if (" + loop.break_flag + ") break;\n";
            }
            // The next clause follows the body, so its line goes back, with
            // its items on it.
            if (const auto begin = form.next.position_of(0)) {
                place_on_line(expression_options, output, statement, begin->line);
            }
            auto items = next_statements(next_items);
            items.pop_back();
            output += nested_indent + items + "\n";
            output += indent + "}\n";
            break;
        }
        if (!empty_guard.empty()) output += indent + empty_guard + "\n";
        output += indent + "for (" + parameter + " : " + condition + ") {\n";
        if (!assertion.empty()) {
            place_on_line(expression_options, output, statement, parameter_line);
            output += nested_indent + assertion + "\n";
        }
        render_labeled_iteration(cpp1_label(form), form.body, output, depth + 1, loop_options);
        output += indent + "}\n";
        break;
    }
    case statement_kind::break_statement:
    case statement_kind::continue_statement: {
        // A jump from a nested loop sets its target's flag and leaves this loop.
        const auto& jump = statement.as<statement::jump_form>();
        const auto breaks = statement.kind == statement_kind::break_statement;
        output += indent + (jump.crosses_loops
            ? jump_flag(cpp1_label(jump.label, jump.label_instance)) +
                (breaks ? " = 1; " : " = 2; ") + leave_loop(loop)
            : breaks ? leave_loop(loop) : std::string{"continue;"}) + "\n";
        break;
    }
    case statement_kind::contract_statement: {
        const auto& form = statement.as<statement::contract_form>();
        if (form.group == "unevaluated") break;
        auto check = render_contract_check(form, expression_options, &statement);
        check.front().insert(0, indent);
        check.back() += "\n";
        append_on_line(expression_options.anchor, output, check,
                       kept_line(expression_options, output, statement));
        break;
    }
    case statement_kind::return_statement: {
        // Postconditions are checked after the returned value is computed, and
        // before a returned name is moved into the result.
        const auto& text = statement.as<statement::expression_form>().text;
        const auto name = returned_name(text);
        // The statement begins on the line of the returned value.
        const auto breaks = breaks_before(statement, text);
        output += breaks;
        begin += breaks.size();
        output += indent +
            (expression_options.run_postconditions && (text.empty() || !name.empty())
                ? "cpp2_finally_presuccess.run(); " : "");
        const auto options = text_options_for(text_key::part::text);
        const auto returned = [&](const std::string& value) {
            return value_return_check(expression_options, statement_key(statement), value) +
                "return " + value + ";\n";
        };
        const auto deferred_read = !name.empty() &&
            std::find(expression_options.deferred_names.begin(),
                      expression_options.deferred_names.end(),
                      name) != expression_options.deferred_names.end();
        const auto owned = expression_options.plan != nullptr &&
            expression_options.plan->value_returns.contains(statement_key(statement));
        const auto deferred_local = expression_options.wrapped_parameters.find(name) != nullptr;
        if (owned && (deferred_read || deferred_local)) {
            // The `decltype(auto)` result is a value: a copy, or the moved
            // value of a deferred local, which is an object.
            const auto value = render_cpp1_expression(text, options);
            output += (deferred_local ? std::string{}
                           : value_return_check(expression_options, statement_key(statement),
                                                value)) +
                "return std::remove_cvref_t<decltype(" + value + ")>(" + value + ");\n";
        }
        else if (deferred_read && !expression_options.forwarding_return) {
            // A copy, so that a defer neither sees the name moved from nor
            // changes the result.
            output += returned("std::as_const(" + render_cpp1_expression(text, options) + ")");
        }
        else if (is_list_expression(text) ||
                 (expression_options.braced_return_list && is_braced_initializer(text))) {
            output += "return " + render_returned_initializer(text, expression_options, options) +
                ";\n";
        }
        else if (!text.empty()) {
            output += returned(render_cpp1_expression(text, options));
        }
        else if (!expression_options.named_return_value.empty()) {
            output += "return " + expression_options.named_return_value + ";\n";
        }
        else {
            output += "return;\n";
        }
        break;
    }
    }
    if (const auto hoisted = take_try_hoists(expression_options); !hoisted.empty()) {
        output.tail().insert(begin + indent.size(), hoisted);
    }
}

auto render_statements(const std::vector<std::unique_ptr<statement>>& statements,
                       line_text& output, int depth, lowering_options& expression_options,
                       const loop_context* loop) -> void {
    for (const auto& statement : statements) {
        render_statement(*statement, output, depth, expression_options, loop);
    }
}

auto is_main_args_entry_point(const ir_declaration& declaration) -> bool {
    if (!declaration.is_entry_point || declaration.parameters.size() != 1) return false;
    return is_main_args_parameter(declaration.parameters.front());
}

auto is_assignment_operator(const ir_declaration& declaration) -> bool {
    return declaration.scope == declaration_scope::type_scope && is_assignment(declaration);
}

// A deduced parameter with a default, `y := 2`, `x: *_ = g&` or
// `y: const _ = 2`, deduces its type from an explicit template parameter whose
// default is the default argument's type below the written `*` and `const`,
// since Cpp1 deduces nothing from a default argument. A typed `forward`
// parameter's default is of its declared type, `forward s: std::string = "c"`.
auto has_defaulted_type(const declaration_signature& declaration,
                        const parameter& parsed_parameter) -> bool {
    if (parsed_parameter.default_value.empty() || parsed_parameter.is_variadic ||
        parsed_parameter.passing == passing_style::out) {
        return false;
    }
    return has_deduced_type(parsed_parameter.type) ||
        (parsed_parameter.passing == passing_style::forward &&
         !is_dependent_parameter_type(declaration, parsed_parameter.type));
}

// An `in`, `copy` or `inout` parameter `x: _ is C` deduces its value type, so
// it lowers to `C auto`, which Cpp1 orders by subsumption.
auto is_constrained_auto(const parameter& parsed_parameter) -> bool {
    const auto* constraint = parsed_parameter.type.constraint();
    // `A & B auto` is not Cpp1, so an operator constraint goes in a requires clause.
    return constraint != nullptr && !constraint->is_operator() &&
        (parsed_parameter.passing == passing_style::in ||
         parsed_parameter.passing == passing_style::in_ref ||
         parsed_parameter.passing == passing_style::copy ||
         parsed_parameter.passing == passing_style::inout);
}

// Whether a parameter needs an invented template parameter for its type: one
// with a defaulted type, a generic `out` one other than a pack, which takes the
// caller's `cpp2::impl::out<T>`, so that an explicit template argument gives
// `T`, and `x: _ is C` that is not `C auto`, an operator constraint or a
// `move` or `forward` one, since Cpp1 orders overloads by a constraint on a
// template parameter but not on `decltype(x)`.
auto needs_invented_type(const declaration_signature& declaration,
                         const parameter& parsed_parameter) -> bool {
    if (has_defaulted_type(declaration, parsed_parameter)) return true;
    if (parsed_parameter.passing == passing_style::out && !parsed_parameter.is_variadic &&
        !is_this_parameter(parsed_parameter) && has_deduced_type(parsed_parameter.type)) {
        return true;
    }
    return parsed_parameter.type.is_wildcard() && parsed_parameter.type.constraint() != nullptr &&
        !is_constrained_auto(parsed_parameter) && !parsed_parameter.is_variadic;
}

// Whether a parameter's type is an invented template parameter: one that
// needs it, and one that Cpp1 would declare with `auto` (`x: _`, `x: *_`,
// or a typed `forward` one) before one that needs it, since Cpp1 appends the
// template parameters of `auto` after the written ones, so that explicit
// template arguments are given in parameter order. A pack keeps `auto`.
auto has_invented_type(const declaration_signature& declaration,
                       const parameter& parsed_parameter) -> bool {
    if (needs_invented_type(declaration, parsed_parameter)) return true;
    const auto& parameters = declaration.parameters;
    if (parsed_parameter.is_variadic || is_this_parameter(parsed_parameter) ||
        is_that_parameter(parsed_parameter) ||
        !(has_deduced_type(parsed_parameter.type) ||
          (parsed_parameter.passing == passing_style::forward &&
           !has_deduced_type(parsed_parameter.type) &&
           !is_dependent_parameter_type(declaration, parsed_parameter.type))) ||
        parameters.empty() || &parsed_parameter < parameters.data() ||
        &parsed_parameter >= parameters.data() + parameters.size()) {
        return false;
    }
    return std::any_of(&parsed_parameter + 1, parameters.data() + parameters.size(),
        [&](const parameter& later) { return needs_invented_type(declaration, later); });
}

// Whether `parsed_parameter` is a deduced `move x: _` without an invented type,
// whose type `cpp2::not_lvalue_reference auto` binds only rvalues. GCC
// matches the atom of the concept on a placeholder across overloads, though
// not one on `decltype(x)`.
auto is_move_placeholder(const declaration_signature& declaration,
                         const parameter& parsed_parameter) -> bool {
    return parsed_parameter.passing == passing_style::move &&
        parsed_parameter.type.is_wildcard() && !is_this_parameter(parsed_parameter) &&
        !is_that_parameter(parsed_parameter) &&
        !has_invented_type(declaration, parsed_parameter);
}

// The invented template parameter of the parameter at `ordinal`. A function
// expression's also names the expression, since its lambda may be in a
// template that has one for a parameter of the same name.
auto invented_type_name(const declaration_signature& declaration,
                        const parameter& parsed_parameter, std::size_t ordinal) -> std::string {
    auto name = "__cpp2_type_" + render_parameter_name(parsed_parameter, ordinal);
    if (is_function_expression_name(declaration.name)) {
        name += declaration.name.substr(std::string_view{"__cpp2_function_expression"}.size());
    }
    return name;
}

// The type an invented template parameter's constraint checks: a `forward`
// parameter's deduces `T&` for an lvalue.
auto invented_type_subject(const declaration_signature& declaration,
                           const parameter& parsed_parameter, std::size_t ordinal) -> std::string {
    const auto name = invented_type_name(declaration, parsed_parameter, ordinal);
    return parsed_parameter.passing == passing_style::forward
        ? "std::remove_cvref_t<" + name + ">" : name;
}

// With `keep_lines`, a parameter on a later source line of the declaration
// begins on it.
auto render_function_parameters(const ir_declaration& declaration, bool with_defaults,
                                const scope_model* scopes = nullptr, bool keep_lines = false)
    -> std::string {
    if (is_main_args_entry_point(declaration)) return "int const argc_, char** argv_";
    const auto is_special_member_that = [&](const parameter& value, std::size_t index) {
        return index == 1 && is_that_parameter(value) &&
            (declaration.special_member ==
                 ir_declaration::special_member_kind::copy_assignment ||
             declaration.special_member ==
                 ir_declaration::special_member_kind::move_assignment);
    };
    auto result = std::string{};
    auto first = true;
    auto line = declaration.span.begin.line;
    for (std::size_t index = 0; index < declaration.parameters.size(); ++index) {
        const auto& parsed_parameter = declaration.parameters[index];
        if (declaration.scope == declaration_scope::type_scope &&
            is_this_parameter(parsed_parameter)) {
            continue;
        }
        const auto begin = parsed_parameter.name_span.begin;
        const auto breaks = keep_lines && begin.line > line &&
            begin.line <= declaration.span.end.line && begin.column < generated_column
            ? begin.line - line : 0;
        if (!first) result += breaks == 0 ? ", " : ",";
        first = false;
        result += std::string(breaks, '\n');
        line += breaks;
        // A typed pack deduces its elements, which a constraint converts.
        auto type = parsed_parameter.type.is_wildcard() ||
                is_typed_pack(declaration, parsed_parameter)
            ? std::string{"auto"} : render_cpp1_type(parsed_parameter.type);
        if (has_invented_type(declaration, parsed_parameter)) {
            type = invented_type_name(declaration, parsed_parameter, index + 1);
            // `x: *_` is `T*`.
            if (!parsed_parameter.type.is_wildcard() && has_deduced_type(parsed_parameter.type)) {
                auto invented = parsed_parameter.type;
                invented.core() = parse_type(type);
                type = render_cpp1_type(invented);
            }
        }
        else if (is_constrained_auto(parsed_parameter)) {
            type = render_cpp1_type(*parsed_parameter.type.constraint()) + " auto";
        }
        else if (is_move_placeholder(declaration, parsed_parameter)) {
            type = "cpp2::not_lvalue_reference auto";
        }
        if (is_special_member_that(parsed_parameter, index) ||
            (is_member_that(declaration, index) && !declaration.special_member_owner.empty())) {
            type = render_cpp1_type(declaration.special_member_owner);
        }
        const auto declarator = (parsed_parameter.is_variadic ? "..." : "") +
            render_parameter_name(parsed_parameter, index + 1);
        // A deduced default that is a function expression, `f := :(x) = x;`,
        // is a value of the template parameter's closure type, which a second
        // lambda would not have.
        const auto closure = !closure_default(parsed_parameter).empty() &&
            has_invented_type(declaration, parsed_parameter);
        const auto name = declarator +
            (with_defaults && !parsed_parameter.default_value.empty() &&
             !is_assignment_operator(declaration)
                ? " = " + (closure
                      ? invented_type_name(declaration, parsed_parameter, index + 1) + "{}"
                      : render_default_argument(parsed_parameter.default_value,
                            parsed_parameter.type, scopes,
                            scopes != nullptr && declaration.symbol != invalid_symbol
                                ? scopes->inside(declaration.symbol) : scope_point{}))
                : std::string{});
        // `that` may be unused, as in a type with no members; upstream marks it there.
        const auto prefix = is_special_member_that(parsed_parameter, index) ||
                is_member_that(declaration, index)
            ? std::string{"[[maybe_unused]] "}
            : std::string{parameter_unused_prefix(parsed_parameter)};
        // A function type passed `in` or `copy` is passed by value; other
        // passing styles qualify it as one type name.
        if (parsed_parameter.type.core().is_function() &&
            !is_typed_pack(declaration, parsed_parameter)) {
            if (parsed_parameter.passing == passing_style::in ||
                parsed_parameter.passing == passing_style::copy) {
                result += prefix +
                    render_cpp1_type_declaration(parsed_parameter.type, declarator) +
                    name.substr(declarator.size());
                continue;
            }
            type = "std::type_identity_t<" + render_cpp1_type(parsed_parameter.type) + ">";
        }
        // A constructor's type naming its class's template parameter is deduced
        // by class template argument deduction. A pack of an enclosing class's
        // pack is `in` as a single parameter is, so an override that names
        // the elements has the same signature.
        if (parsed_parameter.passing == passing_style::in &&
            !is_typed_pack(declaration, parsed_parameter) &&
            !has_deduced_type(parsed_parameter.type) &&
            !is_dependent_parameter_type(declaration, parsed_parameter.type) &&
            !mentions_template_parameter(declaration.owner_template_parameters,
                                         parsed_parameter.type) &&
            !names_enclosing_function_template_parameter(declaration, parsed_parameter.type) &&
            !is_member_that(declaration, index)) {
            result += prefix + "cpp2::impl::in<" + type + "> " + name;
            continue;
        }
        if (parsed_parameter.passing == passing_style::out &&
            !has_deduced_type(parsed_parameter.type)) {
            result += prefix + "cpp2::impl::out<" + type + "> " + name;
            continue;
        }
        // A generic `out` parameter takes the caller's `cpp2::impl::out` by value,
        // of its invented type if it has one; outside a constructor, whose
        // member initializers may initialize it, the prolog copies it.
        if (parsed_parameter.passing == passing_style::out && !is_this_parameter(parsed_parameter)) {
            result += prefix + (has_invented_type(declaration, parsed_parameter)
                                    ? "cpp2::impl::out<" + type + ">" : std::string{"auto"}) +
                " " + name + (is_constructor(declaration) ? "" : "_");
            continue;
        }
        auto qualifier = std::string_view{};
        switch (parsed_parameter.passing) {
        case passing_style::in: qualifier = " const&"; break;
        case passing_style::in_ref: qualifier = " const&"; break;
        case passing_style::inout:
        case passing_style::out: qualifier = "&"; break;
        case passing_style::move: qualifier = "&&"; break;
        case passing_style::forward:
            // A type naming a template parameter deduces, so it needs no constraint.
            if (!is_dependent_parameter_type(declaration, parsed_parameter.type) &&
                !has_invented_type(declaration, parsed_parameter)) {
                type = "auto";
            }
            qualifier = "&&";
            break;
        case passing_style::copy: break;
        }
        result += prefix + type + std::string{qualifier} + " " + name;
    }
    return result;
}

auto has_void_return(const ir_declaration& declaration) -> bool {
    const auto form = return_form_of(declaration);
    // `main: () = expr;` returns nothing, as `main: () = { expr; }` does.
    return form == return_form::implicit_void ||
        (form == return_form::implicit_deduced && declaration.is_entry_point) ||
        (form == return_form::declared && declaration.type.is_void());
}

auto function_return_type(const ir_declaration& declaration) -> std::string {
    const auto form = return_form_of(declaration);
    switch (form) {
    case return_form::deduced_forwarding: return "decltype(auto)";
    case return_form::deduced_forwarding_ref: return "auto&&";
    case return_form::deduced_value: return "auto";
    default: break;
    }
    // A `void` `main` is `int main` in Cpp1.
    if (declaration.is_entry_point && has_void_return(declaration)) return "int";
    switch (form) {
    case return_form::implicit_void:
    case return_form::implicit_deduced:
        if (is_assignment_operator(declaration) &&
            !declaration.special_member_owner.empty()) {
            return render_name(declaration.special_member_owner) + "&";
        }
        return form == return_form::implicit_void ? "void" : "decltype(auto)";
    case return_form::declared_forwarding: {
        // `-> forward const T` is const already.
        const auto receiver_is_const = declaration.scope == declaration_scope::type_scope &&
            has_receiver(declaration, passing_style::in) &&
            declaration.type.kind != type_kind::constant;
        // A reference to a function type, as to a function type parameter, is to
        // one type name.
        const auto type = declaration.type.core().is_function()
            ? "std::type_identity_t<" + render_cpp1_type(declaration.type) + ">"
            : render_cpp1_type(declaration.type);
        return type + (receiver_is_const ? " const&" : "&");
    }
    default: break;
    }
    // The named-return struct of a function template is a template too; a
    // function expression returns its single named value's type.
    const auto arguments =
        declaration.named_returns.empty() || is_function_expression_name(declaration.name)
        ? std::string{} : render_template_arguments(declaration);
    return render_cpp1_type(declaration.type) + arguments;
}

auto function_prolog(const ir_declaration& declaration) -> std::string {
    auto result = is_main_args_entry_point(declaration)
        ? std::string{"auto const args = cpp2::make_args(argc_, argv_);"}
        : std::string{};
    for (std::size_t index = 0; index < declaration.parameters.size(); ++index) {
        const auto& parameter = declaration.parameters[index];
        if (parameter.passing != passing_style::out || !has_deduced_type(parameter.type) ||
            is_this_parameter(parameter) || is_constructor(declaration)) {
            continue;
        }
        const auto name = render_parameter_name(parameter, index + 1);
        if (!result.empty()) result += " ";
        result += "auto " + name + " = cpp2::impl::out(" + name + "_);";
    }
    return result;
}

// One typed, unnamed return value, as `-> T` or `-> forward T`.
auto has_typed_return(const ir_declaration& declaration) -> bool {
    const auto form = return_form_of(declaration);
    return declaration.named_returns.empty() && !has_void_return(declaration) &&
        (form == return_form::declared || form == return_form::declared_forwarding);
}

// An expression body that returns nothing, or a `throw` statement, is a statement.
auto uses_expression_statement_body(const ir_declaration& declaration) -> bool {
    const auto& tokens = declaration.body.tree().tokens;
    return has_void_return(declaration) || has_receiver(declaration, passing_style::out) ||
        declaration.special_member == ir_declaration::special_member_kind::destructor ||
        (!tokens.empty() && tokens.front().text == "throw");
}

auto parameter_forward_constraint(const ir_declaration& declaration,
                                  const parameter& parsed_parameter,
                                  std::size_t ordinal) -> std::string {
    if (parsed_parameter.passing != passing_style::forward || parsed_parameter.is_variadic ||
        has_deduced_type(parsed_parameter.type) ||
        is_dependent_parameter_type(declaration, parsed_parameter.type)) {
        return {};
    }
    const auto name = render_parameter_name(parsed_parameter, ordinal);
    // The generated `@struct` constructor initializes its member with braces,
    // which do not narrow.
    if (declaration.is_generated) {
        return "requires { std::type_identity_t<" + render_cpp1_type(parsed_parameter.type) +
            ">{CPP2_FORWARD(" + name + ")}; }";
    }
    return "std::is_convertible_v<CPP2_TYPEOF(" + name + "), std::add_const_t<" +
        render_cpp1_type(parsed_parameter.type) + ">&>";
}

// `cpp2::not_lvalue_reference<T>` for a `move` parameter whose `&&` is a
// forwarding reference, as for `x: T` with `T` a type parameter of the
// function or an invented one, or `<decltype(xs)>` for a typed pack
// `xs...: X`, since a `move` parameter takes only rvalues. A concept, so it
// subsumes itself in another overload; GCC matches its atoms only for a
// named type.
auto parameter_move_constraint(const ir_declaration& declaration,
                               const parameter& parsed_parameter,
                               std::size_t ordinal) -> std::string {
    if (parsed_parameter.passing != passing_style::move || is_this_parameter(parsed_parameter) ||
        is_that_parameter(parsed_parameter)) {
        return {};
    }
    const auto& type = parsed_parameter.type;
    if (is_move_placeholder(declaration, parsed_parameter)) return {};
    const auto type_parameter = type.kind == type_kind::name && type.components.size() == 1 &&
        !type.is_global && !type.components.front().has_arguments &&
        std::ranges::any_of(declaration.template_parameters, [&](const auto& value) {
            return value.name == type.components.front().identifier;
        });
    const auto invented = type.is_wildcard() && has_invented_type(declaration, parsed_parameter);
    if (!type_parameter && !type.is_wildcard() && !is_typed_pack(declaration, parsed_parameter)) {
        return {};
    }
    const auto check = "cpp2::not_lvalue_reference<" +
        (type_parameter ? render_cpp1_type(type)
         : invented     ? invented_type_name(declaration, parsed_parameter, ordinal)
                        : "decltype(" + render_parameter_name(parsed_parameter, ordinal) + ")") +
        ">";
    return parsed_parameter.is_variadic ? "(" + check + " && ...)" : check;
}

// `(std::is_convertible_v<CPP2_TYPEOF(x), std::add_const_t<T>&> && ...)` for a typed
// pack `x...: T`, which binds an argument of type `T` that cannot be copied or moved.
auto parameter_pack_constraint(const ir_declaration& declaration,
                               const parameter& parsed_parameter,
                               std::size_t ordinal) -> std::string {
    if (!is_typed_pack(declaration, parsed_parameter)) return {};
    return "(std::is_convertible_v<CPP2_TYPEOF(" +
        render_parameter_name(parsed_parameter, ordinal) + "), std::add_const_t<" +
        render_cpp1_type(parsed_parameter.type) + ">&> && ...)";
}

// One condition of a `requires` clause; a compound one, `a && b` or `a || b`
// from an operator constraint, is parenthesized when joined with others.
struct constraint_condition final {
    std::string text;
    bool compound = false;
};

// The check of `constraint` on `subject`, folded over `&&` for a pack.
auto constraint_check(const type_id& constraint, const std::string& subject, bool variadic)
    -> constraint_condition {
    auto check = render_cpp1_constraint(constraint, subject);
    if (!variadic) return {std::move(check), constraint.is_operator()};
    return {"(" + (constraint.is_operator() ? "(" + check + ")" : check) + " && ...)", false};
}

// `C<CPP2_TYPEOF(x), args...>` for a `move` or `forward` parameter
// `x: _ is C<args...>`, folded over `&&` for a pack `xs...: _ is C`.
auto parameter_type_constraint(const ir_declaration& declaration,
                               const parameter& parsed_parameter,
                               std::size_t ordinal) -> constraint_condition {
    const auto* constraint = parsed_parameter.type.constraint();
    if (constraint == nullptr || is_constrained_auto(parsed_parameter)) return {};
    // An invented type is the template parameter's. Another generic `out`
    // parameter, `x_` outside a constructor, is the caller's
    // `cpp2::impl::out<T>`, constraining `T`.
    const auto name = render_parameter_name(parsed_parameter, ordinal);
    const auto subject = has_invented_type(declaration, parsed_parameter)
        ? invented_type_subject(declaration, parsed_parameter, ordinal)
        : parsed_parameter.passing == passing_style::out && !is_this_parameter(parsed_parameter)
        ? "CPP2_TYPEOF(" + name + (is_constructor(declaration) ? "" : "_") + ".value())"
        : "CPP2_TYPEOF(" + name + ")";
    return constraint_check(*constraint, subject, parsed_parameter.is_variadic);
}

// The conditions of the template parameters `T: A & B` and `T: A | B` of
// `declaration`, whose unnamed parameters are named as `render_template_prefix` does.
auto template_parameter_conditions(const declaration_signature& declaration)
    -> std::vector<constraint_condition> {
    const auto& parameters = declaration.template_parameters;
    const auto suffix = declaration.scope == declaration_scope::type_scope
        ? "_" + declaration.name : std::string{};
    auto conditions = std::vector<constraint_condition>{};
    for (std::size_t index = 0; index < parameters.size(); ++index) {
        const auto& parameter = parameters[index];
        if (parameter.constraint.empty()) continue;
        auto name = render_name(parameter.name);
        if (name.empty()) name = "UnnamedTemplateParam" + std::to_string(index + 1) + suffix;
        conditions.push_back(constraint_check(parameter.constraint, name, parameter.is_variadic));
    }
    return conditions;
}

auto join_conditions(const std::vector<constraint_condition>& conditions) -> std::string {
    if (conditions.size() == 1) return conditions.front().text;
    auto result = std::string{};
    for (const auto& condition : conditions) {
        if (!result.empty()) result += " && ";
        result += condition.compound ? "(" + condition.text + ")" : condition.text;
    }
    return result;
}

auto function_constraint(
    const ir_declaration& declaration, const scope_model* scopes,
    const wrapped_parameter_list& wrapped = {}) -> std::string {
    auto conditions = template_parameter_conditions(declaration);
    if (!declaration.requires_clause.empty()) {
        // The function's own `out` parameters come first.
        auto names = wrapped_parameter_list{};
        for (const auto& parameter : declaration.parameters) {
            if (parameter.passing == passing_style::out && !is_this_parameter(parameter) &&
                !parameter.type.is_wildcard()) {
                names.push_back({parameter.name, render_cpp1_type(parameter.type), true, nullptr});
            }
        }
        for (const auto& value : wrapped) names.push_back(value);
        conditions.push_back({render_requires_clause(declaration, scopes, names)});
    }
    for (std::size_t index = 0; index < declaration.parameters.size(); ++index) {
        const auto& parsed_parameter = declaration.parameters[index];
        for (auto condition : {parameter_type_constraint(declaration, parsed_parameter, index + 1),
                               constraint_condition{parameter_forward_constraint(
                                   declaration, parsed_parameter, index + 1)},
                               constraint_condition{parameter_move_constraint(
                                   declaration, parsed_parameter, index + 1)},
                               constraint_condition{parameter_pack_constraint(
                                   declaration, parsed_parameter, index + 1)}}) {
            if (!condition.text.empty()) conditions.push_back(std::move(condition));
        }
    }
    // A converting constructor or assignment from `_` does not take over the
    // copy and move of its own type; an `out` one is no copy.
    if ((is_constructor(declaration) || is_assignment(declaration)) &&
        declaration.parameters.size() == 2 && declaration.parameters[1].type.is_wildcard() &&
        declaration.parameters[1].passing != passing_style::out &&
        !is_that_parameter(declaration.parameters[1]) && !declaration.parameters[1].is_variadic) {
        conditions.push_back({"!std::same_as<std::remove_cvref_t<decltype(" +
            render_parameter_name(declaration.parameters[1], 2) + ")>, " +
            render_name(declaration.special_member_owner) + ">"});
    }
    return join_conditions(conditions);
}

// The template parameters of `declaration`, with one for each defaulted
// parameter of deduced type. Default arguments belong only on the first declaration.
auto cpp1_template_parameters(const ir_declaration& declaration, const scope_model* scopes,
                              bool with_defaults) -> std::vector<cpp1_template_parameter> {
    const auto point = scopes != nullptr && declaration.symbol != invalid_symbol
        ? scopes->inside(declaration.symbol) : scope_point{};
    auto parameters = std::vector<cpp1_template_parameter>{};
    for (const auto& parameter : declaration.template_parameters) {
        parameters.push_back(render_template_parameter(parameter, scopes, point));
    }
    if (declaration.kind == declaration_kind::function) {
        for (std::size_t index = 0; index < declaration.parameters.size(); ++index) {
            const auto& parameter = declaration.parameters[index];
            if (!has_invented_type(declaration, parameter)) continue;
            auto added = cpp1_template_parameter{};
            added.name = invented_type_name(declaration, parameter, index + 1);
            // A pointee's constraint, `x: *_ is C`, constrains it too; any
            // other constraint goes in the requires clause.
            const auto* pointee = parameter.type.is_wildcard() ? nullptr
                : parameter.type.core().constraint();
            added.kind = is_constrained_auto(parameter)
                ? render_cpp1_type(*parameter.type.constraint())
                : pointee != nullptr ? render_cpp1_type(*pointee)
                : "typename";
            if (has_defaulted_type(declaration, parameter) &&
                !has_deduced_type(parameter.type)) {
                added.default_argument = render_cpp1_type(parameter.type);
            }
            else if (has_defaulted_type(declaration, parameter)) {
                auto type = "std::remove_cvref_t<decltype(" +
                    render_default_argument(parameter.default_value, parameter.type) + ")>";
                // Each `*` takes the pointee, whose `const` the pattern gives.
                for (const auto* layer = &parameter.type; !layer->is_wildcard();
                     layer = &layer->children.front()) {
                    if (layer->kind == type_kind::pointer) {
                        type = "std::remove_cv_t<std::remove_pointer_t<" + type + ">>";
                    }
                }
                added.default_argument = std::move(type);
            }
            parameters.push_back(std::move(added));
        }
    }
    if (!with_defaults) {
        for (auto& parameter : parameters) parameter.default_argument.clear();
    }
    return parameters;
}

auto render_template_prefix(const ir_declaration& declaration, const scope_model* scopes,
                            bool with_defaults = true) -> std::string {
    return render_template_parameters(cpp1_template_parameters(declaration, scopes, with_defaults),
        declaration.scope == declaration_scope::type_scope ? "_" + declaration.name : "");
}

// The names of the class templates that a Cpp1 line of the file being lowered
// on this thread declares a deduction guide for, `box(T) -> box<T>;`.
thread_local const std::set<std::string, std::less<>>* cpp1_guided_types = nullptr;

class cpp1_guides_scope final {
public:
    explicit cpp1_guides_scope(const source_text& source) : previous_{cpp1_guided_types} {
        for (const auto& line : source.lines()) {
            if (line.category != source_category::cpp1) continue;
            const auto text = std::string_view{line.text};
            const auto arrow = text.rfind("->");
            const auto open = text.substr(0, arrow).find('(');
            if (arrow == std::string_view::npos || open == std::string_view::npos) continue;
            auto begin = open;
            while (begin > 0 && text[begin - 1] == ' ') --begin;
            const auto end = begin;
            while (begin > 0 && detail::is_identifier_continue(text[begin - 1])) --begin;
            const auto name = text.substr(begin, end - begin);
            const auto result = text.find_first_not_of(' ', arrow + 2);
            if (!name.empty() && result != std::string_view::npos &&
                text.substr(result, name.size()) == name &&
                (result + name.size() == text.size() ||
                 !detail::is_identifier_continue(text[result + name.size()]))) {
                guided_.emplace(name);
            }
        }
        cpp1_guided_types = &guided_;
    }
    ~cpp1_guides_scope() { cpp1_guided_types = previous_; }
    cpp1_guides_scope(const cpp1_guides_scope&) = delete;
    auto operator=(const cpp1_guides_scope&) -> cpp1_guides_scope& = delete;

private:
    std::set<std::string, std::less<>> guided_;
    const std::set<std::string, std::less<>>* previous_;
};

// A constructor's typed `forward` parameter naming the type's template
// parameters is a constrained `auto&&`, from which class template argument
// deduction deduces nothing, so deduction guides, in the scope that declares
// the type, read it as `in`, and keep the type's template parameter defaults
// and the constructor's.
// A default argument may name the type's members, so there is one guide for
// each number of arguments instead, and none for a constructor whose
// parameter types name a member or are deduced, nor for a type that a Cpp1
// line declares a guide for, which would be ambiguous with them.
auto render_deduction_guides(const ir_declaration& type, const scope_model* scopes) -> std::string {
    if (type.template_parameters.empty() ||
        (cpp1_guided_types != nullptr && cpp1_guided_types->contains(type.name))) {
        return {};
    }
    auto result = std::string{};
    // A guide for the same parameters, from another constructor, is left out.
    auto rendered = std::set<std::string>{};
    for (const auto& member : type.members) {
        if (member.special_member != ir_declaration::special_member_kind::converting_constructor) {
            continue;
        }
        auto guide = member;
        guide.owner_template_parameters = type.template_parameters;
        auto forwards = false;
        for (auto& parsed_parameter : guide.parameters) {
            if (parsed_parameter.passing != passing_style::forward ||
                has_deduced_type(parsed_parameter.type) ||
                !mentions_template_parameter(type.template_parameters, parsed_parameter.type)) {
                continue;
            }
            parsed_parameter.passing = passing_style::in;
            forwards = true;
        }
        // Outside the type, its members are not found.
        const auto names_member = [&](const parameter& parsed_parameter) {
            return !is_this_parameter(parsed_parameter) &&
                std::ranges::any_of(type.members, [&](const ir_declaration& other) {
                    return other.kind != declaration_kind::function &&
                        mentions_name(parsed_parameter.type, other.name);
                });
        };
        // A deduction guide's parameters cannot be placeholders such as `auto`.
        const auto is_placeholder = [&](const parameter& parsed_parameter) {
            return !is_this_parameter(parsed_parameter) &&
                ((has_deduced_type(parsed_parameter.type) &&
                  !has_invented_type(guide, parsed_parameter)) ||
                 is_typed_pack(guide, parsed_parameter));
        };
        if (!forwards || std::ranges::any_of(guide.parameters, names_member) ||
            std::ranges::any_of(guide.parameters, is_placeholder)) {
            continue;
        }
        const auto all = guide.parameters;
        auto required = all.size();
        while (!all[required - 1].default_value.empty()) --required;
        for (auto count = required; count <= all.size(); ++count) {
            guide.parameters.assign(all.begin(), all.begin() + static_cast<std::ptrdiff_t>(count));
            auto parameters = cpp1_template_parameters(type, scopes, true);
            // The constructor's own template parameters keep their defaults,
            // unless one names a member, which is not found outside the type.
            auto own = cpp1_template_parameters(guide, scopes, true);
            for (std::size_t index = 0; index < own.size(); ++index) {
                const auto* written = index < guide.template_parameters.size()
                    ? &guide.template_parameters[index] : nullptr;
                if (written == nullptr || std::ranges::any_of(type.members,
                        [&](const ir_declaration& other) {
                            return mentions_name(written->default_type, other.name) ||
                                std::ranges::any_of(written->default_value.tree().tokens,
                                    [&](const auto& token) { return token.text == other.name; });
                        })) {
                    own[index].default_argument.clear();
                }
                parameters.push_back(std::move(own[index]));
            }
            auto unnamed = guide;
            for (auto& parsed_parameter : unnamed.parameters) {
                if (!is_this_parameter(parsed_parameter)) parsed_parameter.name.clear();
            }
            const auto prefix = render_template_parameters(parameters,
                type.scope == declaration_scope::type_scope ? "_" + type.name : "");
            if (!rendered.insert(prefix + render_function_parameters(unnamed, false)).second) {
                continue;
            }
            result += "\n" + prefix + (is_explicit_constructor(member) ? "explicit " : "") +
                render_name(type.name) + "(" + render_function_parameters(guide, false) +
                ") -> " + render_name(type.name) + render_template_arguments(type) + ";";
        }
    }
    return result;
}

auto render_constraint(const ir_declaration& declaration, const scope_model* scopes)
    -> std::string {
    auto conditions = template_parameter_conditions(declaration);
    if (!declaration.requires_clause.empty()) {
        conditions.push_back({render_requires_clause(declaration, scopes)});
    }
    if (conditions.empty()) return {};
    return "requires (" + join_conditions(conditions) + ") ";
}

auto render_function_constraint(
    const ir_declaration& declaration, const scope_model* scopes,
    const wrapped_parameter_list& wrapped = {}) -> std::string {
    const auto conditions = function_constraint(declaration, scopes, wrapped);
    if (conditions.empty()) return {};
    return " requires (" + conditions + ")";
}

// `with_defaults` includes default arguments, which belong only on the first
// declaration of a function.
auto this_specifier(const ir_declaration& declaration) -> virtual_specifier {
    const auto* this_parameter = receiver(declaration);
    return this_parameter == nullptr ? virtual_specifier::none : this_parameter->this_specifier;
}

auto virtual_prefix(const ir_declaration& declaration) -> std::string {
    return this_specifier(declaration) == virtual_specifier::virtual_function ? "virtual " : "";
}

// A virtual function without a body is pure.
auto is_pure_virtual(const ir_declaration& declaration) -> bool {
    const auto specifier = this_specifier(declaration);
    return (specifier == virtual_specifier::virtual_function ||
            specifier == virtual_specifier::override_function) &&
        declaration.body.empty() && !declaration.function_statements;
}

// A written virtual destructor without a body is pure, and defined after the
// type, since every derived destructor calls it; a generated one is empty.
auto is_pure_virtual_destructor(const ir_declaration& declaration) -> bool {
    return declaration.special_member == ir_declaration::special_member_kind::destructor &&
        !declaration.is_generated && is_pure_virtual(declaration);
}

// A member `operator==` or `operator<=>` without a body is defaulted.
auto is_defaulted_comparison(const ir_declaration& declaration) -> bool {
    return declaration.scope == declaration_scope::type_scope &&
        (declaration.name == "operator==" || declaration.name == "operator<=>") &&
        declaration.body.empty() && !declaration.function_statements;
}

// Whether `declaration` is a copy or move function that a metafunction
// generates memberwise, which `= default` is, constexpr where it can be.
auto is_defaulted_value_set(const ir_declaration& declaration) -> bool {
    using kind = ir_declaration::special_member_kind;
    return declaration.is_generated && declaration.cpp1_body.empty() &&
        declaration.body.empty() && declaration.contracts.empty() &&
        (!declaration.function_statements ||
         declaration.function_statements->statements.empty()) &&
        declaration.parameters.size() == 2 && is_that_parameter(declaration.parameters[1]) &&
        (declaration.special_member == kind::copy_constructor ||
         declaration.special_member == kind::move_constructor ||
         declaration.special_member == kind::copy_assignment ||
         declaration.special_member == kind::move_assignment);
}

// functions.md: a function that returns a value is `[[nodiscard]]`. As upstream,
// assignment, increment, decrement and stream operators are not, nor are
// function expressions.
auto nodiscard_prefix(const ir_declaration& declaration) -> std::string {
    static const auto exempt = std::set<std::string_view>{
        "operator+=", "operator-=", "operator*=", "operator/=", "operator%=",
        "operator&=", "operator|=", "operator^=", "operator<<=", "operator>>=",
        "operator++", "operator--", "operator<<", "operator>>"};
    const auto form = return_form_of(declaration);
    if (form == return_form::implicit_void || form == return_form::implicit_deduced ||
        declaration.special_member != ir_declaration::special_member_kind::none ||
        exempt.contains(declaration.name) ||
        is_function_expression_name(declaration.name) ||
        function_return_type(declaration) == "void") {
        return {};
    }
    return "[[nodiscard]] ";
}

// A `qualifier` such as `X::` names the type of an out-of-line member
// definition, which repeats no `explicit`, `virtual`, `override`, or `final`.
auto render_function_signature(const ir_declaration& declaration, bool with_defaults,
                               std::string_view qualifier = {},
                               const scope_model* scopes = nullptr) -> std::string {
    const auto in_class = qualifier.empty();
    const auto owner = std::string{qualifier} + render_name(declaration.special_member_owner);
    if (declaration.special_member ==
        ir_declaration::special_member_kind::user_default_constructor) {
        // `explicit` would keep `{}` from copy-list-initializing a value.
        return owner + "()";
    }
    if (declaration.special_member ==
        ir_declaration::special_member_kind::defaulted_default_constructor) {
        return render_name(declaration.special_member_owner) + "() = default";
    }
    if (declaration.special_member ==
        ir_declaration::special_member_kind::copy_constructor) {
        return owner + "([[maybe_unused]] " + render_name(declaration.special_member_owner) +
            " const& that)";
    }
    if (declaration.special_member ==
        ir_declaration::special_member_kind::move_constructor) {
        // One generated from a `throws` copy may throw.
        return owner + "([[maybe_unused]] " + render_name(declaration.special_member_owner) +
            "&& that)" + (declaration.throws ? "" : " noexcept");
    }
    if (declaration.special_member ==
        ir_declaration::special_member_kind::destructor) {
        const auto owner_name = render_name(declaration.special_member_owner);
        if (!in_class) return std::string{qualifier} + "~" + owner_name + "() noexcept";
        const auto specifier = this_specifier(declaration);
        return virtual_prefix(declaration) + "~" + owner_name + "() noexcept" +
            (specifier == virtual_specifier::override_function ? " override"
             : specifier == virtual_specifier::final_function ? " final" : "");
    }
    if (declaration.special_member ==
        ir_declaration::special_member_kind::converting_constructor) {
        return (in_class && is_explicit_constructor(declaration) ? "explicit " : "") + owner + "(" +
            render_function_parameters(declaration, with_defaults, scopes, true) + ")";
    }
    auto result = "auto " + std::string{qualifier} + render_name(declaration.name) + "(" +
        render_function_parameters(declaration, with_defaults, scopes, true) + ")";
    if (declaration.special_member ==
        ir_declaration::special_member_kind::move_assignment && !declaration.throws) {
        result += " noexcept";
    }
    const auto specifier = this_specifier(declaration);
    if (const auto* this_parameter = receiver(declaration);
        this_parameter != nullptr && specifier != virtual_specifier::none) {
        // Virtual functions have no ref-qualifier, so they can override Cpp1 functions.
        if (this_parameter->passing == passing_style::in ||
            this_parameter->passing == passing_style::in_ref) {
            result += " const";
        }
    }
    else if (this_parameter != nullptr && !is_assignment_operator(declaration) &&
        declaration.scope == declaration_scope::type_scope) {
        switch (this_parameter->passing) {
        case passing_style::in: result += " const&"; break;
        case passing_style::in_ref: result += " const&"; break;
        case passing_style::inout: result += "&"; break;
        case passing_style::out: result += "&"; break;
        case passing_style::move: result += "&&"; break;
        case passing_style::forward: result += "&&"; break;
        case passing_style::copy: break;
        }
    }
    // As upstream, `swap(this, that)` is implicitly noexcept.
    if (declaration.name == "swap" && declaration.parameters.size() == 2 &&
        is_this_parameter(declaration.parameters[0]) && declaration.parameters[1].name == "that") {
        result += " noexcept";
    }
    result += " -> " + function_return_type(declaration);
    if (!in_class) return result;
    if (specifier == virtual_specifier::override_function) result += " override";
    if (specifier == virtual_specifier::final_function) result += " final";
    return virtual_prefix(declaration) + result;
}

// As upstream, `operator++` and `operator--` taking only their operand also
// define the postfix form, which returns a copy taken before the prefix
// operator, unless their type cannot be copied.
auto postfix_counterpart(const ir_declaration& declaration) -> std::optional<ir_declaration> {
    if (declaration.kind != declaration_kind::function || declaration.omits_postfix ||
        (declaration.name != "operator++" && declaration.name != "operator--") ||
        declaration.parameters.size() != 1) {
        return std::nullopt;
    }
    auto result = declaration;
    result.parameters.push_back({passing_style::copy, parse_type("int"), "_"});
    if (result.deduction == return_deduction::by_forwarding_typed) result.deduction = return_deduction::none;
    else if (result.deduction != return_deduction::none) result.deduction = return_deduction::by_value;
    result.contracts.clear();
    result.function_statements.reset();
    result.body = {};
    result.cpp1_body.clear();
    result.alias.clear();
    // A template of an operand `CPP2_T` that is `X` and can be copied, for an
    // operand type `X` that may not be copyable.
    if (declaration.postfix_if_copyable) {
        auto parameter = template_parameter{};
        parameter.name = "CPP2_T";
        result.requires_clause = parsed_expression{"std::same_as<CPP2_T, " +
            result.parameters.front().type.text + "> && std::copy_constructible<CPP2_T>"};
        result.template_parameters = {std::move(parameter)};
        result.parameters.front().type = parse_type("CPP2_T");
        if (result.type.text == declaration.parameters.front().type.text) {
            result.type = parse_type("CPP2_T");
        }
    }
    return result;
}

auto render_postfix_signature(const ir_declaration& postfix, const scope_model* scopes,
                              std::string_view qualifier = {}, bool is_inline = false)
    -> std::string {
    return render_template_prefix(postfix, scopes) + (is_inline ? "inline " : "") +
        (postfix.is_constexpr ? "constexpr " : "") +
        render_function_signature(postfix, false, qualifier) +
        render_function_constraint(postfix, scopes);
}

auto postfix_operand(const ir_declaration& postfix) -> std::string {
    return is_this_parameter(postfix.parameters.front())
        ? std::string{"*this"} : render_parameter_name(postfix.parameters.front(), 1);
}

// Whether the result struct of the member function `function` names a type
// that is incomplete where the function is declared, also in a template
// argument, as `std::optional<T>` may need it complete: one of `types`, which
// enclose it, or a nested type defined after one of them. The struct is then
// declared in its type and defined after the outermost one.
auto is_named_return_struct_defined_after(const ir_declaration& function,
                                          const enclosing_type* types) -> bool {
    if (function.kind != declaration_kind::function || function.named_returns.size() < 2) {
        return false;
    }
    auto held = complete_type_names(function);
    for (const auto& named : function.named_returns) {
        auto names = std::set<std::string>{};
        add_type_names(named.value.type, names, true);
        for (const auto& name : names) {
            const auto& types = alias_types(name);
            held.insert(types.begin(), types.end());
        }
        held.merge(names);
    }
    for (; types != nullptr; types = types->outer) {
        if (held.contains(types->type->name)) return true;
        for (const auto* nested : nested_types_defined_after(*types->type)) {
            if (held.contains(nested->name)) return true;
        }
    }
    return false;
}

// `struct f_ret { int a; int b; }; ` for `f: () -> (a: int, b: int)`, and
// `using f_ret = int; ` for `f: () -> (a: int)`, on the line of the
// declaration it precedes, so that both map to the function's source line.
// With `declared_only`, `struct f_ret; `; with `qualifier`, `struct X::f_ret
// {...}; ` defines the struct of a member of `X` after `X`. With `space`, a
// namespace-scope struct is in the inline namespace `space`, so that the
// structs of two translation units do not violate the one-definition rule.
auto render_named_return_struct(const ir_declaration& declaration, bool declared_only = false,
                                std::string_view qualifier = {}, std::string_view space = {})
    -> std::string {
    if (declaration.named_returns.empty()) return {};
    // A function template's struct takes its template parameters.
    auto parameters = std::vector<cpp1_template_parameter>{};
    for (const auto& parameter : declaration.template_parameters) {
        parameters.push_back(render_template_parameter(parameter));
        parameters.back().default_argument.clear();
    }
    const auto head = render_template_parameters(parameters,
        declaration.scope == declaration_scope::type_scope ? "_" + declaration.name : "");
    if (declaration.named_returns.size() == 1) {
        return head + "using " + declaration.type.text + " = " +
            render_cpp1_type(declaration.named_returns.front().value.type) + "; ";
    }
    auto result = head + "struct " + std::string{qualifier} + declaration.type.text;
    if (declared_only) return result + "; ";
    result += " {";
    for (const auto& named : declaration.named_returns) {
        result += " " + render_cpp1_type_declaration(named.value.type,
                                                     render_name(named.value.name)) + ";";
    }
    result += " }; ";
    if (space.empty() || declaration.scope == declaration_scope::type_scope) return result;
    return "inline namespace " + std::string{space} + " { " + result + "} ";
}

// `{ std::move(a.value()), std::move(b) }`; deferred values are unwrapped. A
// single value returns as itself: `a`, or `std::move(a.value())` if deferred.
// With `copy` (in a function with a defer, which may read them), the values
// are copied rather than moved.
auto render_named_return_value(const ir_declaration& declaration, bool copy) -> std::string {
    const auto value = [&](const initialized_parameter& named) {
        const auto name = render_name(named.value.name);
        if (copy) {
            return named.initializer.empty() ? name + ".value()" : "std::as_const(" + name + ")";
        }
        return "std::move(" + name + (named.initializer.empty() ? ".value())" : ")");
    };
    if (declaration.named_returns.size() == 1) {
        const auto& named = declaration.named_returns.front();
        return named.initializer.empty() || copy ? value(named) : render_name(named.value.name);
    }
    auto result = std::string{"{ "};
    for (const auto& named : declaration.named_returns) {
        if (result.size() > 2) result += ", ";
        result += value(named);
    }
    return result + " }";
}

// Whether a member initializer sets a pack of bases, `this: Ts...`.
auto is_base_pack(const ir_declaration::member_initializer& base) -> bool {
    return base.is_base && base.member.ends_with("...");
}

// The base type of a member initializer, `Ts` for a pack of bases. Its member
// templates of a dependent scope take `template`, but not `typename`.
auto render_base_type(const ir_declaration::member_initializer& base,
                      const cpp1_expression_options& options) -> std::string {
    auto type = parse_dependent_type(
        is_base_pack(base) ? base.member.substr(0, base.member.size() - 3) : base.member,
        options.scopes, options.point);
    type.is_dependent = false;
    type.has_type_marker = false;
    return render_cpp1_type(type);
}

// The value of a member initializer; for a pack of bases, `Ts... = ts...;`
// gives the pattern `ts`.
auto initializer_value(const ir_declaration::member_initializer& base) -> parsed_expression {
    return parsed_expression{is_base_pack(base) && base.value.ends_with("...")
                                 ? base.value.substr(0, base.value.size() - 3) : base.value};
}

// Whether a base's value is `that` or `(that)`, a copy or move from `that`.
auto is_that_value(std::string_view value) -> bool {
    return value == "that" || value == "(that)";
}

// A base copied or moved from `that` is cast so the base's own copy or move
// is chosen over any converting constructor or assignment. A leading
// `Base = that;` moves at the last use of `that`.
auto render_base_from_that(const ir_declaration::member_initializer& base,
                           const cpp1_expression_options& options) -> std::string {
    const auto moves = base.move_that ||
        (base.source && render_cpp1_expression(parsed_expression{base.value}, options)
                            .find("cpp2::move(that)") != std::string::npos);
    return "static_cast<" + render_base_type(base, options) + (moves ? "&&" : " const&") + ">(that)";
}

// An expression statement's text as in a function body, without its semicolon.
auto render_statement_text(const statement& value, const lowering_options& options)
    -> std::string {
    const auto& text = value.as<statement::expression_form>().text;
    auto rendered =
        render_cpp1_expression(text, statement_text_options(options, value));
    while (!rendered.empty() && (rendered.back() == ';' || rendered.back() == ' ')) {
        rendered.pop_back();
    }
    return rendered;
}

// The last uses in the value of the `member = value;` statement `source`:
// those after the `=`.
auto initializer_last_uses(const statement* source, const lowering_options& options)
    -> std::vector<last_use> {
    if (source == nullptr || options.plan == nullptr) return {};
    const auto& text = source->as<statement::expression_form>().text;
    const auto* uses = last_uses_in(options, statement_key(*source));
    if (uses == nullptr) return {};
    const auto& tokens = text.tree().tokens;
    const auto equals = std::find_if(tokens.begin(), tokens.end(),
                                     [](const auto& token) { return token.text == "="; });
    const auto offset = static_cast<std::size_t>(equals - tokens.begin()) + 1;
    auto result = std::vector<last_use>{};
    for (auto use : *uses) {
        if (use.path.empty() || use.path.front() < offset) continue;
        use.path.front() -= offset;
        result.push_back(std::move(use));
    }
    return result;
}

// Rendered text in pieces, each with the source line it begins on, or 0 to
// continue the line before it.
using line_pieces = std::vector<std::pair<std::uint32_t, std::string>>;

auto joined_text(const line_pieces& pieces) -> std::string {
    auto result = std::string{};
    for (const auto& piece : pieces) result += piece.second;
    return result;
}

// Appends `pieces` to `output`, which `anchor` describes, beginning each piece
// that has a line on it where the text before it ends on another line, and
// indenting each piece that begins an output line by `indent`.
auto append_pieces(line_anchor& anchor, line_text& output, const line_pieces& pieces,
                   std::string_view indent) -> void {
    for (const auto& [line, text] : pieces) {
        if (line != 0 && anchor.lines.at_end(output) != line) {
            if (!output.ends_with_newline()) output += "\n";
            place_on_line(anchor, output, line);
        }
        if (output.ends_with_newline()) output += indent;
        output += text;
    }
}

// The source line of `position` in `declaration`. A generated position, at a
// generated column or where a generated declaration begins, is on the line of
// a generated declaration and on none (0) in a written one. A member generated
// from a written one, as the assignment from `(out this, x)`, shares its
// statements and their lines.
auto own_line(const ir_declaration& declaration, source_position position) -> std::uint32_t {
    const auto generated = position.column >= generated_column ||
        (declaration.is_generated && position.line == declaration.span.begin.line &&
         position.column == declaration.span.begin.column);
    if (!generated) return position.line;
    return declaration.is_generated ? declaration.span.begin.line : 0;
}

// The source line of the statement `source` of `declaration`, or 0 for none
// or a generated one.
auto statement_line(const ir_declaration& declaration, const statement* source)
    -> std::uint32_t {
    return source == nullptr ? 0 : own_line(declaration, source->span.begin);
}

// The source line of the value of the `member = value;` statement `source` of
// `declaration`, or 0 for none or a generated one.
auto value_line(const ir_declaration& declaration, const statement* source) -> std::uint32_t {
    if (statement_line(declaration, source) == 0) return 0;
    const auto& text = source->as<statement::expression_form>().text;
    const auto& tokens = text.tree().tokens;
    const auto equals = std::find_if(tokens.begin(), tokens.end(),
                                     [](const auto& token) { return token.text == "="; });
    const auto begin = equals == tokens.end() ? std::nullopt
        : text.position_of(static_cast<std::size_t>(equals - tokens.begin()) + 1);
    return begin ? begin->line : source->span.begin.line;
}

// A constructor's precondition checks as one expression, each check on the
// line of its `pre`, or empty.
auto precondition_expression(const ir_declaration& declaration,
                             const lowering_options& expression_options) -> line_pieces {
    auto checks = line_pieces{};
    for (const auto* contract : function_contracts(declaration, false)) {
        const auto line = own_line(declaration, contract->begin);
        auto separator = std::string{" "};
        for (auto& segment : render_contract_check(*contract, expression_options)) {
            checks.emplace_back(line, separator + segment);
            separator.clear();
        }
    }
    if (checks.empty()) return checks;
    checks.insert(checks.begin(), {0, "[&]{"});
    checks.emplace_back(0, " }()");
    return checks;
}

// Whether an initializer's value begins with a pack expansion, `xs...` or
// `(f(xs)..., 1)`, which evaluates its first value once for each element, or
// with a list, `((a, b), c)` or `((), c)`, which is no value to join to.
auto begins_without_value(const parsed_expression& value) -> bool {
    const auto& tree = value.tree();
    const auto& root = single_expression(tree);
    const auto list = is_expression_list(value) && !root.children.empty();
    const auto& first = list ? root.children.front() : root;
    return (first.last > first.first && tree.tokens[first.last - 1].text == "...") ||
        (list && first.kind == expression_kind::group && is_list_group(tree.tokens, first));
}

struct rendered_member_initializers final {
    // `: a{x}, b{y}`, each on the line of the statement it replaces.
    line_pieces pieces;
    // The `out` parameter initializations no value follows, for the body.
    line_pieces remaining;
    // Whether the precondition checks were placed before the first value.
    bool checked = false;
};

// The precondition checks `checks`, then the `out` parameter initializations,
// precede the first value an initializer evaluates, joined to its first
// element by the comma operator; with `after_bases`, the checks precede the
// first data member's.
auto render_member_initializers(const ir_declaration& declaration,
                                lowering_options expression_options,
                                const line_pieces& checks = {},
                                bool after_bases = false) -> rendered_member_initializers {
    auto output = rendered_member_initializers{};
    if (declaration.member_initializers.empty()) return output;
    auto& pieces = output.pieces;
    auto first = true;
    auto out_initializations = line_pieces{};
    const auto sources = initializer_sources{declaration};
    for (const auto& initializer : declaration.member_initializers) {
        const auto* source = sources.find(initializer);
        // A member's initializer is on the line of its value.
        const auto line = initializer.member.empty() ? statement_line(declaration, source)
                                                     : value_line(declaration, source);
        if (initializer.member.empty()) {
            out_initializations.emplace_back(
                line, render_statement_text(*source, expression_options) + ", ");
            continue;
        }
        pieces.emplace_back(line, first ? ": " : ", ");
        auto& result = pieces.back().second;
        first = false;
        const auto uses = initializer_last_uses(source, expression_options);
        auto options = expression_options;
        if (source != nullptr) options.last_uses = &uses;
        // A pack of bases is initialized as `Ts{ts}...`.
        const auto value = initializer_value(initializer);
        const auto name = initializer.is_base ? render_base_type(initializer, expression_options)
                                              : render_name(initializer.member);
        const auto expansion = is_base_pack(initializer) ? "..." : "";
        const auto from_that = initializer.is_base && is_that_value(initializer.value);
        const auto checks_here = !output.checked && !checks.empty() &&
            !(after_bases && initializer.is_base);
        auto prefix = checks_here ? checks : line_pieces{};
        if (!prefix.empty()) prefix.emplace_back(0, ", ");
        prefix.insert(prefix.end(), out_initializations.begin(), out_initializations.end());
        // A helper base, an aggregate, is given its member constructed as
        // `m{value}` would be, `H{T{value}}`, which may call an explicit
        // constructor and take a list.
        const auto held = from_that || !initializer.is_base || initializer.type.empty()
            ? std::string{}
            : braced_value_type(initializer.type, options.scopes, options.point);
        // A data member or a helper base's member initialized from one value
        // that may already have its type, which `M{x}` could take as an
        // initializer_list's element, is direct-initialized: a copy or move
        // from `that` as `m(that.m)`, any other value as
        // `m(cpp2::impl::braced<M>(x))`. So is a base copied or moved from
        // `that`, `B(static_cast<B const&>(that))`; a base set from another
        // value keeps `B{x}`, since an abstract `B` cannot be a `braced` result.
        const auto held_type = !initializer.is_base || !initializer.type.empty()
            ? initializer.type
            : parse_type(is_base_pack(initializer)
                             ? initializer.member.substr(0, initializer.member.size() - 3)
                             : initializer.member);
        const auto copies_that = from_that || (!initializer.is_base && !initializer.source &&
            (initializer.value == "that." + render_name(initializer.member) ||
             initializer.value == "cpp2::move(that)." + render_name(initializer.member)));
        // So is a member whose type may be a reference, which
        // `cpp2::impl::braced` rejects binding a temporary that it would outlive.
        const auto direct = (!initializer.is_base || !initializer.type.empty() || from_that) &&
            !held_type.empty() && !is_list_initializer(value) &&
            (initializes_through_braced(held_type, value, options) ||
             (!initializer.is_base && !value.empty() &&
              may_be_reference_type(held_type, options.scopes, options.point)));
        const auto open = !direct ? "{" + (held.empty() ? "" : held + "{")
            : !held.empty() ? "{cpp2::impl::braced<" + render_cpp1_type(held_type) + ">("
            : copies_that ? std::string{"("}
            : "(cpp2::impl::braced<" + render_cpp1_type(held_type) + ">(";
        const auto close = std::string{!direct ? (held.empty() ? "}" : "}}")
                                       : !held.empty() ? ")}" : copies_that ? ")" : "))"};
        // A pack of bases, or a value that begins with an expansion, may
        // evaluate its first value any number of times, and a list cannot
        // be joined to, so the prefix precedes a later value or the body.
        if (!prefix.empty() && !is_base_pack(initializer) &&
            (from_that || (!is_empty_initializer(value.source()) &&
                           !begins_without_value(value)))) {
            auto items = from_that ? std::vector{render_base_from_that(initializer, options)}
                : is_expression_list(value) ? render_cpp1_expression_items(value, options)
                : std::vector{render_cpp1_expression(value, options)};
            result += name + open + "(";
            pieces.insert(pieces.end(), prefix.begin(), prefix.end());
            auto rest = std::string{};
            for (auto index = std::size_t{0}; index < items.size(); ++index) {
                rest += (index == 0 ? "" : ", ") + items[index] + (index == 0 ? ")" : "");
            }
            pieces.emplace_back(line, rest + close + expansion);
            output.checked = output.checked || checks_here;
            out_initializations.clear();
            continue;
        }
        if (direct) {
            result += name + open +
                (from_that ? render_base_from_that(initializer, options)
                           : render_initializer(value, options).text) +
                close + expansion;
            continue;
        }
        result += from_that
            ? name + "{" + render_base_from_that(initializer, options) + "}"
            : !held.empty()
            ? name + "{" + held + render_object_initializer(value, options) + "}"
            : initializer.is_base || is_braced_initializer(value)
            ? name + render_object_initializer(value, options)
            : name + "{" + render_cpp1_expression(value, options) + "}";
        result += expansion;
    }
    if (!out_initializations.empty()) {
        auto& last = out_initializations.back().second;
        last.resize(last.size() - 2);
        output.remaining = std::move(out_initializations);
    }
    return output;
}

// As upstream, the member functions of a type outside any function are declared
// in the type and defined after all type definitions.
enum class member_mode : std::uint8_t {
    // Member functions are defined in their type.
    inline_body,
    // Member functions are only declared in their type.
    declaration,
    // An out-of-line definition of a member function.
    definition,
};

// Experiment `lazy`: a lazy object is a `cpp2::lazy<T>` holder, whose
// initializer is a function it runs on the first use, which returns
// `T{init}`, or `std::type_identity_t<T>{init}` when `T` is not a simple type
// specifier, such as `int const*`.
auto render_lazy_declarator(const type_id& type, std::string_view name) -> std::string {
    return "cpp2::lazy<" + render_cpp1_type(type) + "> " + std::string{name};
}

auto render_lazy_initializer(const type_id& type, const parsed_expression& initializer,
                             const cpp1_expression_options& expression_options) -> std::string {
    return "{[]{ return " + render_typed_initializer(initializer, type,
        value_initialized_type(type), expression_options) + "; }}";
}

// A namespace-scope object is declared `extern` in source order and defined
// after the function definitions, as upstream.
auto is_deferred_object(const ir_declaration& declaration) -> bool {
    return declaration.kind == declaration_kind::object && declaration.alias.empty() &&
        declaration.cpp1_text.empty() && declaration.template_parameters.empty() &&
        !declaration.type.is_wildcard() &&
        (declaration.scope == declaration_scope::file ||
         declaration.scope == declaration_scope::namespace_scope);
}

// Whether a definition in a header is `inline`: a function defined outside its
// class, other than `main`, or an object at namespace scope that is not
// already `inline constexpr`.
auto is_inline_in_header(const ir_declaration& declaration, member_mode mode,
                         std::string_view lambda_head) -> bool {
    const auto at_namespace_scope = declaration.scope == declaration_scope::file ||
        declaration.scope == declaration_scope::namespace_scope;
    if (declaration.kind == declaration_kind::object) {
        return at_namespace_scope && declaration.alias.empty();
    }
    return declaration.kind == declaration_kind::function && lambda_head.empty() &&
        !is_function_expression_name(declaration.name) &&
        (mode == member_mode::definition ||
         (mode == member_mode::inline_body && at_namespace_scope)) &&
        !declaration.is_entry_point;
}

// Whether a type member function is defined outside its type in `declaration`
// mode. A constexpr one is defined in its type, so that a constant after the
// type can evaluate it, unless it is in `options.members_defined_late` or
// `options.aliases_defined_early`, as is one in `options.deduced_members_in_class`.
auto is_defined_out_of_line(const ir_declaration& declaration, const lowering_options& options)
    -> bool {
    using kind = ir_declaration::special_member_kind;
    return declaration.kind == declaration_kind::function &&
        declaration.scope == declaration_scope::type_scope && declaration.cpp1_text.empty() &&
        declaration.alias.empty() &&
        ((!declaration.is_constexpr &&
          (options.deduced_members_in_class == nullptr ||
           !options.deduced_members_in_class->contains(&declaration))) ||
         (options.members_defined_late != nullptr &&
                                       options.members_defined_late->contains(&declaration)) ||
         (options.aliases_defined_early != nullptr &&
          options.aliases_defined_early->contains(&declaration))) &&
        declaration.special_member != kind::defaulted_default_constructor &&
        declaration.special_member != kind::deleted_copy_constructor &&
        declaration.special_member != kind::deleted_copy_assignment &&
        !is_defaulted_value_set(declaration) &&
        (!is_pure_virtual(declaration) || is_pure_virtual_destructor(declaration)) &&
        !is_defaulted_comparison(declaration);
}

// A nested type of `type`, other than an alias.
auto is_nested_type(const ir_declaration& member) -> bool {
    return member.kind == declaration_kind::type && member.alias.empty();
}

// Whether `type` or one of its nested types is named `name` or has a member
// function named `name`.
auto has_type_or_member_function(const ir_declaration& type, std::string_view name) -> bool {
    return type.name == name || std::ranges::any_of(type.members, [&](const ir_declaration& member) {
        return (member.kind == declaration_kind::function && member.name == name) ||
            (is_nested_type(member) && has_type_or_member_function(member, name));
    });
}

// The names that the body of each function expression of the program being
// lowered on this thread mentions, by its name.
thread_local const std::map<std::string, std::vector<std::string>, std::less<>>*
    program_function_expression_bodies = nullptr;

auto function_expression_body_names(std::string_view name) -> const std::vector<std::string>* {
    if (program_function_expression_bodies == nullptr) return nullptr;
    const auto found = program_function_expression_bodies->find(name);
    return found == program_function_expression_bodies->end() ? nullptr : &found->second;
}

// Whether `type` or a nested type of it declares the member function `name`.
auto has_member_function(const ir_declaration& type, std::string_view name) -> bool {
    return std::ranges::any_of(type.members, [&](const ir_declaration& member) {
        return (member.kind == declaration_kind::function && member.name == name) ||
            (is_nested_type(member) && has_member_function(member, name));
    });
}

// Whether each alias is defined out of line, or none while it is being decided.
using alias_decisions = std::map<const ir_declaration*, std::optional<bool>>;

auto alias_defined_out_of_line(const ir_declaration& type, const ir_declaration& member,
                               alias_decisions& decided,
                               std::span<const ir_declaration* const> enclosing = {}) -> bool;

// The nested type `name` of `outer` that is defined in it, so complete there.
auto nested_type_complete_in(const ir_declaration& outer, std::string_view name)
    -> const ir_declaration* {
    const auto after = nested_types_defined_after(outer);
    for (const auto& member : outer.members) {
        if (is_nested_type(member) && member.alias.empty() && member.name == name &&
            std::ranges::find(after, &member) == after.end()) {
            return &member;
        }
    }
    return nullptr;
}

// The scope that `parts`, all but the last of a qualified name in `type`,
// names: `type` itself or nested types complete in it.
auto complete_scope_in(const ir_declaration& type, const std::vector<std::string_view>& parts,
                       std::size_t count) -> const ir_declaration* {
    // Also through an alias of `type` when it is not a template.
    const auto names_type = parts.front() == type.name ||
        (type.template_parameters.empty() &&
         alias_types(parts.front()) == std::set<std::string>{type.name});
    const auto* scope = names_type ? &type : nested_type_complete_in(type, parts.front());
    for (std::size_t index = 1; scope != nullptr && index < count; ++index) {
        scope = nested_type_complete_in(*scope, parts[index]);
    }
    return scope;
}

// Whether `parts`, a qualified name `T::m` in the value of an alias of `type`,
// names a constant `m` defined in `T`, which is `type` or a nested type that
// is complete in it.
auto names_constant_defined_in_class(const ir_declaration& type,
                                     const std::vector<std::string_view>& parts,
                                     alias_decisions& decided) -> bool {
    const auto* scope = complete_scope_in(type, parts, parts.size() - 1);
    if (scope == nullptr) return false;
    return std::ranges::any_of(scope->members, [&](const ir_declaration& constant) {
        return constant.kind == declaration_kind::object && !constant.alias.empty() &&
            constant.name == parts.back() && !alias_defined_out_of_line(*scope, constant, decided);
    });
}

// A type-scope object alias whose type names its enclosing type, which is
// incomplete in the class, or one of its nested types, whose constructors and
// enumerators cannot be evaluated there, or one of the types `enclosing` that
// enclose it or a nested type of one, is declared `static const` there and
// defined after all type definitions, as upstream. So is a typed one whose
// value, also in the body of a function expression it holds, names one of
// these types or a member function of one or of a type enclosing it, which
// the class cannot evaluate before it is complete, other than as the
// qualifier of a constant defined in the class. A typed alias whose value
// names another that is, is too, or a deduced one, which stays in the class,
// whose value names one of these; `decided` holds the aliases decided or
// being decided, for a deduced one whether its value names one.
auto alias_defined_out_of_line(const ir_declaration& type, const ir_declaration& member,
                               alias_decisions& decided,
                               std::span<const ir_declaration* const> enclosing) -> bool {
    if (member.kind != declaration_kind::object || member.alias.empty()) return false;
    if (const auto found = decided.find(&member); found != decided.end()) {
        return found->second.value_or(false);
    }
    // Whether `named` names `scope` or a nested type of it, also through its
    // type aliases.
    auto aliases_seen = std::set<const ir_declaration*>{};
    const auto names_type_in = [&](const auto& self, const type_id& named,
                                   const ir_declaration& scope) -> bool {
        // The types that the program's type aliases `named` names hold whole.
        auto names = std::set<std::string>{};
        add_type_names(named, names);
        auto held = std::set<std::string>{};
        for (const auto& name : names) held.insert(alias_types(name).begin(), alias_types(name).end());
        const auto mentions = [&](const std::string& name) {
            return mentions_name(named, name) || held.contains(name);
        };
        return mentions(scope.name) ||
            std::ranges::any_of(scope.members, [&](const ir_declaration& nested) {
                if (nested.kind != declaration_kind::type || !mentions(nested.name)) {
                    return false;
                }
                if (nested.alias.empty()) return true;
                if (!aliases_seen.insert(&nested).second) return false;
                const auto level = ordering_level{nested};
                return self(self, parse_type(nested.alias), scope);
            });
    };
    if (names_type_in(names_type_in, member.type, type) ||
        std::ranges::any_of(enclosing, [&](const ir_declaration* outer) {
            return names_type_in(names_type_in, member.type, *outer);
        })) {
        decided[&member] = true;
        return true;
    }
    decided.emplace(&member, std::nullopt);
    const auto level = ordering_level{member};
    const auto& tokens = parse_expression_text(member.alias).tokens;
    auto result = false;
    for (std::size_t index = 0; index < tokens.size() && !result;) {
        // The parts of the qualified name that begins here.
        auto parts = std::vector<std::string_view>{};
        auto end = index;
        if (tokens[index].kind == expression_token_kind::identifier &&
            (index == 0 || tokens[index - 1].text != "::")) {
            parts.push_back(tokens[index].text);
            for (end = index + 1; end + 1 < tokens.size() && tokens[end].text == "::" &&
                     tokens[end + 1].kind == expression_token_kind::identifier &&
                     (end + 2 == tokens.size() || tokens[end + 2].text != "<");
                 end += 2) {
                parts.push_back(tokens[end + 1].text);
            }
        }
        if (parts.size() > 1 && names_constant_defined_in_class(type, parts, decided)) {
            index = end;
            continue;
        }
        // `sizeof(inner)` and `alignof(inner)` of a nested type complete in the class.
        if (parts.size() == 1 && (parts.front() == "sizeof" || parts.front() == "alignof") &&
            index + 3 < tokens.size() && tokens[index + 1].text == "(") {
            auto operand = std::vector<std::string_view>{};
            auto close = index + 2;
            while (close < tokens.size() && tokens[close].kind == expression_token_kind::identifier) {
                operand.push_back(tokens[close].text);
                if (close + 2 >= tokens.size() || tokens[close + 1].text != "::") break;
                close += 2;
            }
            if (!operand.empty() && close + 1 < tokens.size() && tokens[close + 1].text == ")" &&
                operand.front() != type.name &&
                complete_scope_in(type, operand, operand.size()) != nullptr) {
                index = close + 2;
                continue;
            }
        }
        // A function expression names what its body names.
        auto texts = std::vector<std::string_view>{};
        if (tokens[index].kind == expression_token_kind::identifier) {
            texts.push_back(tokens[index].text);
        }
        for (std::size_t at = 0; at < texts.size() && !result; ++at) {
            const auto text = texts[at];
            if (const auto* names = function_expression_body_names(text); names != nullptr) {
                for (const auto& name : *names) {
                    if (std::ranges::find(texts, name) == texts.end()) texts.push_back(name);
                }
                continue;
            }
            for (std::size_t begin = 0; begin < text.size() && !result;) {
                const auto part_end = std::min(text.find("::", begin), text.size());
                const auto name = text.substr(begin, part_end - begin);
                result = has_type_or_member_function(type, name) ||
                    std::ranges::any_of(alias_types(name), [&](const std::string& held) {
                        return has_type_or_member_function(type, held);
                    }) ||
                    std::ranges::any_of(enclosing, [&](const ir_declaration* outer) {
                        return has_member_function(*outer, name);
                    }) ||
                    std::ranges::any_of(type.members, [&](const ir_declaration& other) {
                        return other.name == name &&
                            alias_defined_out_of_line(type, other, decided, enclosing);
                    });
                begin = part_end + 2;
            }
        }
        ++index;
    }
    decided[&member] = result;
    return result;
}

// The decisions for the members of the types of the program being lowered on
// this thread, which do not change while it is.
thread_local const alias_decisions* program_alias_decisions = nullptr;

// Decides the aliases of each type of `program` once, while it is lowered.
class program_aliases_scope final {
public:
    program_aliases_scope(const ir_program& program,
                          const std::vector<const ir_declaration*>& function_expressions)
        : previous_{program_alias_decisions}, previous_bodies_{program_function_expression_bodies} {
        for (const auto* expression : function_expressions) {
            auto& names = bodies_[expression->name];
            if (!expression->body.empty()) add_mentioned_names(expression->body.tree(), names);
            if (expression->function_statements != nullptr) {
                add_mentioned_names(expression->function_statements->statements, names);
            }
        }
        program_function_expression_bodies = &bodies_;
        auto enclosing = std::vector<const ir_declaration*>{};
        const auto decide = [&](const auto& self, const ir_declaration& declaration) -> void {
            const auto type = is_nested_type(declaration);
            if (type) enclosing.push_back(&declaration);
            for (const auto& member : declaration.members) self(self, member);
            if (!type) return;
            enclosing.pop_back();
            for (const auto& member : declaration.members) {
                alias_defined_out_of_line(declaration, member, decided_, enclosing);
            }
        };
        for (const auto& declaration : program.declarations) decide(decide, declaration);
        program_alias_decisions = &decided_;
    }
    ~program_aliases_scope() {
        program_alias_decisions = previous_;
        program_function_expression_bodies = previous_bodies_;
    }
    // Defines `member` out of line, after a late constant its value names.
    auto define_out_of_line(const ir_declaration& member) -> void { decided_[&member] = true; }
    program_aliases_scope(const program_aliases_scope&) = delete;
    auto operator=(const program_aliases_scope&) -> program_aliases_scope& = delete;

private:
    alias_decisions decided_;
    const alias_decisions* previous_;
    std::map<std::string, std::vector<std::string>, std::less<>> bodies_;
    const std::map<std::string, std::vector<std::string>, std::less<>>* previous_bodies_;
};

auto is_alias_defined_out_of_line(const ir_declaration& type, const ir_declaration& member)
    -> bool {
    if (member.type.is_wildcard()) return false;
    if (program_alias_decisions != nullptr) {
        if (const auto found = program_alias_decisions->find(&member);
            found != program_alias_decisions->end()) {
            return found->second.value_or(false);
        }
    }
    auto decided = alias_decisions{};
    return alias_defined_out_of_line(type, member, decided);
}

// The members of `type` in order, but each alias defined out of line after
// those its type and value name, and after the nested types they name, whose
// own aliases it may use; a nested type follows those its aliases name.
auto out_of_line_order(const ir_declaration& type) -> std::vector<const ir_declaration*> {
    // The nested types and the aliases defined out of line, by name.
    auto by_name = std::multimap<std::string_view, const ir_declaration*>{};
    auto out_of_line = std::set<const ir_declaration*>{};
    for (const auto& member : type.members) {
        if (is_alias_defined_out_of_line(type, member)) out_of_line.insert(&member);
        if (is_nested_type(member) || out_of_line.contains(&member)) {
            by_name.emplace(member.name, &member);
        }
    }
    auto result = std::vector<const ir_declaration*>{};
    auto placed = std::set<const ir_declaration*>{};
    const auto place = [&](const auto& self, const ir_declaration& member) -> void {
        if (!placed.insert(&member).second) return;
        const auto level = ordering_level{member};
        // Places first the members of `type` that `alias` names.
        const auto place_named = [&](const ir_declaration& alias) {
            for (const auto* text : {&alias.type.text, &alias.alias}) {
                for (const auto& token : parse_expression_text(*text).tokens) {
                    if (token.kind != expression_token_kind::identifier) continue;
                    const auto name = std::string_view{token.text};
                    for (std::size_t begin = 0; begin < name.size();) {
                        const auto end = std::min(name.find("::", begin), name.size());
                        for (auto [other, last] = by_name.equal_range(name.substr(begin, end - begin));
                             other != last; ++other) {
                            self(self, *other->second);
                        }
                        begin = end + 2;
                    }
                }
            }
        };
        const auto place_nested = [&](const auto& inner, const ir_declaration& nested) -> void {
            for (const auto& value : nested.members) {
                if (is_nested_type(value)) inner(inner, value);
                else if (is_alias_defined_out_of_line(nested, value)) place_named(value);
            }
        };
        if (out_of_line.contains(&member)) place_named(member);
        else if (is_nested_type(member)) place_nested(place_nested, member);
        result.push_back(&member);
    };
    for (const auto& member : type.members) place(place, member);
    return result;
}

auto render_declaration(const ir_declaration& declaration,
                        lowering_options expression_options,
                        member_mode mode = member_mode::inline_body,
                        std::string_view qualifier = {}, std::string_view heads = {})
    -> line_text;

// Appends the definitions of the nested types of `type`, at any depth, that
// are defined after their enclosing type, each qualified and after the
// template heads of its enclosing types.
auto render_nested_types_defined_after(const ir_declaration& type, lowering_options options,
                                       member_mode mode, line_text& result,
                                       std::string heads = {}, std::string qualifier = {})
    -> void {
    heads += render_template_prefix(type, options.scopes, false) + render_constraint(type, options.scopes);
    qualifier += render_name(type.name) + render_template_arguments(type) + "::";
    const auto enclosing = enclosing_type{&type, options.enclosing_types};
    options.enclosing_types = &enclosing;
    for (const auto* member : nested_types_defined_after(type)) {
        result += "\n";
        result.begin_line(member->span.begin.line);
        result += heads;
        result.append(render_declaration(*member, options, mode, qualifier));
    }
    for (const auto& member : type.members) {
        if (member.kind == declaration_kind::type && member.alias.empty()) {
            render_nested_types_defined_after(member, options, mode, result, heads, qualifier);
        }
    }
}

// Appends the result structs of the member functions of `type` and its nested
// types that are defined after the outermost type, each qualified and after
// the template heads of its enclosing types.
auto render_named_return_structs_defined_after(const ir_declaration& type,
                                               const lowering_options& options, line_text& result,
                                               std::string heads = {}, std::string qualifier = {},
                                               const enclosing_type* outer = nullptr) -> void {
    heads += render_template_prefix(type, options.scopes, false) + render_constraint(type, options.scopes);
    qualifier += render_name(type.name) + render_template_arguments(type) + "::";
    const auto enclosing = enclosing_type{&type, outer};
    for (const auto& member : type.members) {
        if (is_named_return_struct_defined_after(member, &enclosing)) {
            result += "\n";
            result.begin_line(member.span.begin.line);
            auto text = render_named_return_struct(member, false, qualifier);
            text.pop_back();
            result += heads + text;
        }
        else if (member.kind == declaration_kind::type && member.alias.empty()) {
            render_named_return_structs_defined_after(member, options, result, heads, qualifier,
                                                      &enclosing);
        }
    }
}

// `type` with each bare `name`, which in a class template names its own
// specialization, as `specialization`.
auto with_template_arguments(type_id type, std::string_view name, const type_id& specialization)
    -> type_id {
    if (type.kind == type_kind::name && type.components.size() == 1 && !type.is_global &&
        type.components.front().identifier == name && !type.components.front().has_arguments) {
        return specialization;
    }
    for (auto& child : type.children) child = with_template_arguments(child, name, specialization);
    for (auto& component : type.components) {
        for (auto& argument : component.arguments) {
            argument = with_template_arguments(argument, name, specialization);
        }
    }
    return type;
}

// In `definition` mode, `qualifier` names the member's type, as in `X::`.
auto render_declaration_without_postfix(const ir_declaration& declaration,
                                        lowering_options expression_options,
                                        member_mode mode = member_mode::inline_body,
                                        std::string_view qualifier = {}) -> line_text {
    if (!declaration.cpp1_text.empty()) return declaration.cpp1_text;
    const auto* scopes = expression_options.scopes;
    const auto lambda_head = std::exchange(expression_options.lambda_head, {});
    if (declaration.kind == declaration_kind::function && mode != member_mode::inline_body &&
        !is_defined_out_of_line(declaration, expression_options)) {
        mode = member_mode::inline_body;
    }
    const auto inline_prefix = std::string{
        std::exchange(expression_options.inline_definitions, false) &&
        is_inline_in_header(declaration, mode, lambda_head) ? "inline " : ""};
    if (expression_options.scopes != nullptr) {
        expression_options = options_at(expression_options,
                                        expression_options.scopes->inside(declaration.symbol));
    }
    // A function expression is a Cpp1 lambda, constexpr whenever it can be,
    // so a constant evaluation may also check its contracts.
    if (declaration.kind == declaration_kind::function) {
        expression_options.constant_evaluable = declaration.is_constexpr || !lambda_head.empty();
    }
    // Members of a type are declared or defined in its mode.
    const auto members_mode = mode == member_mode::declaration ? mode : member_mode::inline_body;
    if (expression_options.plan != nullptr) {
        expression_options.that_last_uses =
            expression_options.plan->that_last_uses_in(declaration.symbol);
    }
    switch (declaration.special_member) {
    case ir_declaration::special_member_kind::default_constructor:
        if (mode == member_mode::definition) {
            return inline_prefix + std::string{qualifier} +
                render_name(declaration.special_member_owner) + "() {}";
        }
        return render_name(declaration.special_member_owner) +
            (mode == member_mode::declaration ? "();" : "() {}");
    case ir_declaration::special_member_kind::defaulted_default_constructor:
        // Bases set to `()` are initialized by `= default`, which keeps the
        // constructor constexpr where it can be.
        if (std::any_of(declaration.member_initializers.begin(),
                        declaration.member_initializers.end(), [](const auto& initializer) {
                            return !initializer.is_base || !initializer.type.empty() ||
                                !is_empty_initializer(initializer.value);
                        })) {
            return render_name(declaration.special_member_owner) + "() " +
                joined_text(render_member_initializers(declaration, expression_options).pieces) +
                " { }";
        }
        return render_name(declaration.special_member_owner) + "() = default;";
    case ir_declaration::special_member_kind::copy_constructor:
    case ir_declaration::special_member_kind::move_constructor:
    case ir_declaration::special_member_kind::copy_assignment:
    case ir_declaration::special_member_kind::move_assignment:
        if (is_defaulted_value_set(declaration)) {
            return render_function_signature(declaration, false) + " = default;";
        }
        break;
    case ir_declaration::special_member_kind::user_default_constructor:
    case ir_declaration::special_member_kind::converting_constructor:
    case ir_declaration::special_member_kind::converting_assignment:
        break;
    case ir_declaration::special_member_kind::destructor: {
        auto result = inline_prefix + (declaration.is_constexpr ? "constexpr " : "") +
            render_function_signature(declaration, false,
                mode == member_mode::definition ? qualifier : std::string_view{});
        if (mode == member_mode::declaration) {
            return result + (is_pure_virtual_destructor(declaration) ? " = 0;" : ";");
        }
        if (!declaration.cpp1_body.empty()) return result + " " + declaration.cpp1_body;
        const auto contracts = !declaration.contracts.empty();
        if (!declaration.function_statements && !contracts) {
            if (declaration.body.empty()) return result + " { }";
        }
        auto body = line_text{result + (contracts || declaration.function_statements
                                             ? " {\n" : " { ")};
        auto anchor = line_anchor{&body, {declaration.span.begin.line}, declaration.span.begin, declaration.is_generated};
        body += postcondition_guard(declaration);
        add_function_contracts(declaration, false, anchor, body, expression_options);
        add_function_contracts(declaration, true, anchor, body, expression_options);
        if (declaration.function_statements) {
            auto statement_options = expression_options;
            statement_options.anchor = &anchor;
            render_statements(declaration.function_statements->statements, body, 1,
                              statement_options);
        }
        else if (!declaration.body.empty()) {
            auto body_options = expression_options;
            if (body_options.plan != nullptr) {
                body_options.last_uses = body_options.plan->last_uses_in(
                    {declaration.symbol, text_key::part::body});
            }
            const auto expression = render_cpp1_expression(declaration.body, body_options);
            body += contracts ? "    " + expression + ";\n" : expression + "; ";
        }
        body += "}";
        return body;
    }
    case ir_declaration::special_member_kind::deleted_copy_constructor:
        return render_name(declaration.special_member_owner) + "(" +
            render_name(declaration.special_member_owner) +
            " const&) = delete;";
    case ir_declaration::special_member_kind::deleted_copy_assignment:
        return "auto operator=(" + render_name(declaration.special_member_owner) +
            " const&) -> void = delete;";
    case ir_declaration::special_member_kind::none:
        break;
    }
    auto expression_options_with_out = expression_options;
    for (const auto& parameter : declaration.parameters) {
        if (parameter.passing == passing_style::out && !is_this_parameter(parameter)) {
            expression_options_with_out.wrapped_parameters.push_back({parameter.name,
                parameter.type.is_wildcard() ? std::string{} : render_cpp1_type(parameter.type),
                true,
                expression_options.scopes == nullptr ? nullptr
                    : expression_options.scopes->parameter_of(declaration.symbol, parameter.name)});
        }
    }
    if (declaration.kind == declaration_kind::using_declaration) {
        // A nested type of a dependent base, `using B<T>::Inner;`, is a
        // `typename`, and a nested type template, which Cpp1 cannot name this
        // way, an alias template of it.
        if (const auto* scopes = expression_options.scopes;
            scopes != nullptr && declaration.scope == declaration_scope::type_scope &&
            parse_dependent_type(declaration.using_name, scopes, expression_options.point)
                .is_dependent) {
            const auto* found = scopes->lookup(declaration.using_name, expression_options.point);
            if (found != nullptr) found = scopes->resolve(*found);
            if (found != nullptr && found->kind == scope_model::entry_kind::type &&
                !found->is_template) {
                return "using typename " + render_qualified_name(declaration.using_name) + ";";
            }
            if (found != nullptr && found->kind == scope_model::entry_kind::type &&
                !scopes->has_value_template_parameter(*found)) {
                const auto separator = declaration.using_name.rfind("::");
                const auto arguments = std::string{generated_name_prefix} + "arguments";
                return "template<typename... " + arguments + "> using " +
                    render_name(declaration.using_name.substr(separator + 2)) + " = typename " +
                    render_qualified_name(declaration.using_name.substr(0, separator)) +
                    "::template " + render_name(declaration.using_name.substr(separator + 2)) +
                    "<" + arguments + "...>;";
            }
        }
        return render_using(declaration.using_name);
    }
    if (!declaration.alias.empty()) {
        if (declaration.kind == declaration_kind::namespace_node) {
            return "namespace " + render_name(declaration.name) + " = " +
                render_qualified_name(declaration.alias) + ";";
        }
        if (declaration.kind == declaration_kind::type) {
            // An alias has no scope of its own, so its template parameters are passed.
            auto parameters = std::vector<std::string>{};
            for (const auto& parameter : declaration.template_parameters) {
                parameters.push_back(parameter.name);
            }
            return render_template_prefix(declaration, scopes) + render_constraint(declaration, scopes) +
                "using " + render_name(declaration.name) + " = " +
                render_cpp1_type(parse_dependent_type(declaration.alias, expression_options.scopes,
                                                      expression_options.point,
                                                      std::move(parameters),
                                                      alias_type_options(expression_options))) +
                ";";
        }
    }
    switch (declaration.kind) {
    case declaration_kind::function: {
        // Members are defined where they are declared.
        const auto is_member = declaration.scope == declaration_scope::type_scope;
        // Members and lambdas have no separate first declaration to carry defaults.
        const auto with_defaults = (is_member && mode != member_mode::definition) ||
            is_function_expression_name(declaration.name) || expression_options.first_declaration;
        const auto definition_qualifier =
            mode == member_mode::definition ? qualifier : std::string_view{};
        // A member function without a `this` parameter is static.
        const auto is_static = mode != member_mode::definition &&
            (declaration.is_static_function ||
             (is_member && receiver(declaration) == nullptr &&
              declaration.special_member == ir_declaration::special_member_kind::none));
        auto result = !lambda_head.empty() ? lambda_head
            : render_template_prefix(declaration, scopes, with_defaults) + nodiscard_prefix(declaration) +
                inline_prefix + (is_static ? "static " : "") + (declaration.is_constexpr ? "constexpr " : "") +
                render_function_signature(declaration, with_defaults, definition_qualifier,
                                          scopes);
        if (lambda_head.empty()) result += render_function_constraint(declaration, scopes);
        result += " ";
        if (declaration.scope == declaration_scope::type_scope && mode != member_mode::definition) {
            result = render_named_return_struct(declaration, is_named_return_struct_defined_after(
                declaration, expression_options.enclosing_types)) + result;
        }
        if (mode == member_mode::declaration) {
            result.back() = ';';
            return result;
        }
        // A constructor checks its preconditions before its member initializers
        // evaluate anything, or, when one names the object, after the bases;
        // an assignment checks them before it assigns the members.
        const auto initialization = render_member_initializers(declaration,
            expression_options_with_out,
            is_constructor(declaration)
                ? precondition_expression(declaration, expression_options_with_out)
                : line_pieces{},
            is_constructor(declaration) && expression_options_with_out.scopes != nullptr &&
                precondition_names_object(declaration, *expression_options_with_out.scopes,
                                          expression_options_with_out.point));
        const auto member_initializers = joined_text(initialization.pieces);
        const auto checks_before_assignments = !declaration.that_assignments.empty();
        // Each on the line of the statement it replaces; one that replaces none
        // continues the line before it, the declaration's for the first.
        auto that_assignment_lines = line_pieces{};
        const auto sources = initializer_sources{declaration};
        for (const auto& assignment : declaration.that_assignments) {
            const auto text = initializer_value(assignment);
            const auto* source = sources.find(assignment);
            that_assignment_lines.emplace_back(
                source != nullptr ? statement_line(declaration, source)
                    : that_assignment_lines.empty() ? declaration.span.begin.line : 0,
                "");
            auto& that_assignments = that_assignment_lines.back().second;
            const auto uses = initializer_last_uses(source, expression_options);
            auto options = expression_options;
            if (source != nullptr) options.last_uses = &uses;
            // A list `()` or `(a, b)` sets a member or base as a constructor's
            // `m{a, b}` does, as `M{a, b}`, which may call an explicit constructor;
            // one value `(x)` is braced, so `B = (that)` binds `that` without
            // constructing a `B`.
            const auto is_list = is_list_initializer(text);
            if (is_list && !assignment.is_base && !assignment.type.empty()) {
                auto member_options = expression_options_with_out;
                if (source != nullptr) member_options.last_uses = &uses;
                that_assignments += render_name(assignment.member) + " = " +
                    value_initialized_type(assignment.type) +
                    render_object_initializer(text, member_options) + "; ";
                continue;
            }
            const auto copies_that =
                assignment.value == "that." + render_name(assignment.member) ||
                assignment.value == "cpp2::move(that)." + render_name(assignment.member);
            const auto assigns_braced = !assignment.is_base && !assignment.type.empty() &&
                !copies_that && assignment.type.kind != type_kind::fundamental &&
                (source == nullptr || is_braced_initializer(text));
            // A leading `out` parameter assignment, or member assignment `m = x;`
            // other than from a grouped `(x)`, is rendered as in the body.
            if (source != nullptr && !assignment.is_base && !assigns_braced) {
                that_assignments +=
                    render_statement_text(*source, expression_options_with_out) + "; ";
                continue;
            }
            // A member set from one value, `(x)` by a leading statement or `x`
            // or `(x)` by its default initializer, as a constructor initializes it, is
            // set as `m = x` when it is assignable from `x`, else as `m = M{x}`;
            // a fundamental `m` is assignable.
            if (assigns_braced) {
                if (source != nullptr) {
                    options = expression_options_with_out;
                    options.last_uses = &uses;
                }
                // A grouped list `((a, b))` is one braced element, `m = M{{a, b}}`.
                if (const auto one = render_initializer(text, options); !one.single) {
                    that_assignments += render_name(assignment.member) + " = " +
                        value_initialized_type(assignment.type) + one.text + "; ";
                    continue;
                }
                const auto braced = render_object_initializer(text, options);
                that_assignments += "cpp2::impl::assign_braced(" + render_name(assignment.member) +
                    ", " + braced.substr(1, braced.size() - 2) + "); ";
                continue;
            }
            const auto value = assignment.is_base && is_that_value(assignment.value)
                ? render_base_from_that(assignment, options)
                : assignment.is_base && is_list
                ? render_base_type(assignment, options) +
                    render_object_initializer(text, options)
                : assignment.is_base && is_braced_initializer(text)
                ? render_object_initializer(text, options)
                : render_cpp1_expression(text, options);
            const auto call = render_base_type(assignment, options) + "::operator=(" + value + ")";
            // A pack of bases is assigned by a fold, `(Ts::operator=(ts), ...)`.
            that_assignments += is_base_pack(assignment) ? "(" + call + ", ...); "
                : assignment.is_base ? call + "; "
                : render_name(assignment.member) + " = " + value + "; ";
        }
        const auto that_assignments = joined_text(that_assignment_lines);
        expression_options_with_out.forwarding_return =
            declaration.deduction == return_deduction::by_forwarding ||
            declaration.deduction == return_deduction::by_forwarding_ref ||
            declaration.deduction == return_deduction::by_forwarding_typed;
        expression_options_with_out.reference_return =
            declaration.deduction == return_deduction::by_forwarding_ref ||
            declaration.deduction == return_deduction::by_forwarding_typed;
        // A reference return binds what `(x)` groups, rather than initializing a `T`.
        expression_options_with_out.braced_return_list =
            has_typed_return(declaration) && !expression_options_with_out.reference_return;
        if (expression_options_with_out.braced_return_list &&
            return_form_of(declaration) == return_form::declared) {
            expression_options_with_out.braced_return_type =
                braced_value_type(declaration.type, expression_options_with_out.scopes,
                                  expression_options_with_out.point);
            expression_options_with_out.grouped_return_type =
                grouped_value_type(declaration.type, expression_options_with_out.scopes,
                                   expression_options_with_out.point,
                                   declaration.template_parameters);
            if (!declaration.type.core().is_wildcard()) {
                expression_options_with_out.declared_return_type = &declaration.type;
            }
        }
        if (declaration.function_statements) {
            auto body = line_text{result};
            auto anchor = line_anchor{&body, {declaration.span.begin.line},
                                      declaration.span.begin, declaration.is_generated};
            append_pieces(anchor, body, initialization.pieces, "    ");
            body += " {\n";
            if (const auto prolog = function_prolog(declaration); !prolog.empty()) {
                body += "    " + prolog + "\n";
            }
            const auto& statements = declaration.function_statements->statements;
            // The guard is declared first, or under experiment `defer` after the
            // named return values and before any defer, so that its destructor
            // checks the postconditions after the defers have run, on every exit
            // path, while the named return values exist. An assignment, which has
            // no named return values, takes the captures before it assigns the members.
            const auto defers = ir_detail::has_defer(statements);
            if (!defers || checks_before_assignments) body += postcondition_guard(declaration);
            if (checks_before_assignments) {
                add_function_contracts(declaration, false, anchor, body, expression_options_with_out);
                add_function_contracts(declaration, true, anchor, body, expression_options_with_out);
                if (!that_assignments.empty()) {
                    append_pieces(anchor, body, that_assignment_lines, "    ");
                    body += "\n";
                }
            }
            // The preconditions precede the named return values, whose
            // initializers they guard, and the postconditions follow them.
            const auto add_contracts = [&](bool post) {
                add_function_contracts(declaration, post, anchor, body, expression_options_with_out);
            };
            const auto contracts = [&] {
                if (!initialization.remaining.empty()) {
                    append_pieces(anchor, body, initialization.remaining, "    ");
                    body += ";\n";
                }
                if (checks_before_assignments) return;
                if (defers) body += postcondition_guard(declaration);
                add_contracts(true);
            };
            if (!declaration.named_returns.empty()) {
                expression_options_with_out.named_return_value =
                    render_named_return_value(declaration, defers);
            }
            // An assignment operator's `return;` returns the assigned object.
            if (is_assignment_operator(declaration)) {
                expression_options_with_out.named_return_value = "*this";
            }
            expression_options_with_out.run_postconditions =
                has_postconditions(declaration) && !defers;
            if (defers) {
                for (const auto* contract : function_contracts(declaration, true)) {
                    add_mentioned_names(parse_expression_text(contract->group),
                                        expression_options_with_out.deferred_names);
                    add_mentioned_names(contract->condition.tree(),
                                        expression_options_with_out.deferred_names);
                    add_mentioned_names(contract->message.tree(),
                                        expression_options_with_out.deferred_names);
                    for (const auto& flag : contract->flags) {
                        add_mentioned_names(flag.tree(), expression_options_with_out.deferred_names);
                    }
                }
            }
            auto postconditions = declaration.initializer_statements;
            while (postconditions < statements.size() &&
                   statements[postconditions]->is<statement::declaration_form>() &&
                   statements[postconditions]->as<statement::declaration_form>().declaration &&
                   statements[postconditions]->as<statement::declaration_form>().declaration->is_named_return) {
                ++postconditions;
            }
            // The named return values, the contract checks and the statements
            // keep their lines.
            expression_options_with_out.anchor = &anchor;
            if (!initialization.checked && !checks_before_assignments) add_contracts(false);
            for (auto index = declaration.initializer_statements; index < statements.size();
                 ++index) {
                if (index == postconditions) contracts();
                render_statement(*statements[index], body, 1, expression_options_with_out);
            }
            if (postconditions >= statements.size()) contracts();
            expression_options_with_out.anchor = nullptr;
            if (is_assignment_operator(declaration)) body += "    return *this;\n";
            if (!declaration.named_returns.empty() &&
                (statements.empty() ||
                 statements.back()->kind != statement_kind::return_statement)) {
                body += "    " + std::string{expression_options_with_out.run_postconditions
                    ? "cpp2_finally_presuccess.run(); " : ""} +
                    "return " + expression_options_with_out.named_return_value + ";\n";
            }
            body += "}";
            return body;
        }
        else if (!declaration.cpp1_body.empty()) {
            auto body = declaration.cpp1_body;
            if (is_assignment_operator(declaration)) {
                body.pop_back();
                body += "return *this; }";
            }
            result += member_initializers + " " + body;
        }
        else if (!declaration.body.empty()) {
            const auto prolog = function_prolog(declaration);
            auto prefix = line_text{prolog.empty() ? std::string{} : prolog + " "};
            // The line of the signature's end.
            const auto header = result + member_initializers;
            const auto end = declaration.span.begin.line +
                static_cast<std::uint32_t>(std::count(header.begin(), header.end(), '\n'));
            if (!declaration.contracts.empty()) {
                // The prefix follows the `{ ` on that line.
                prefix = line_text{"\n" + postcondition_guard(declaration)};
                auto anchor = line_anchor{&prefix, {end}, declaration.span.begin,
                                          declaration.is_generated};
                if (!initialization.checked) {
                    add_function_contracts(declaration, false, anchor, prefix,
                                           expression_options_with_out);
                }
                add_function_contracts(declaration, true, anchor, prefix,
                                       expression_options_with_out);
                const auto begin = declaration.body.position_of(0);
                const auto line = begin ? own_line(declaration, *begin)
                    : declaration.is_generated ? declaration.span.begin.line : 0;
                if (line != 0) place_on_line(anchor, prefix, line);
                prefix += "    " + prolog + (prolog.empty() ? "" : " ");
            }
            // A body on a later line than the signature's end begins on its line.
            else if (const auto begin = declaration.body.position_of(0);
                     !declaration.is_generated && begin && begin->column < generated_column) {
                if (begin->line > end) {
                    prefix = line_text{std::string(begin->line - end, '\n') + "    " +
                                       std::string{prefix.pieces().front().text}};
                }
            }
            auto body_options = expression_options_with_out;
            if (body_options.plan != nullptr) {
                body_options.last_uses = body_options.plan->last_uses_in(
                    {declaration.symbol, text_key::part::body});
            }
            // `= _ = value;` discards the value and returns nothing.
            const auto& tokens = declaration.body.tree().tokens;
            const auto is_discard = tokens.size() > 2 && tokens[0].text == "_" &&
                tokens[1].text == "=";
            // The analyses read a discarded value as the text after `=`.
            const auto body = is_discard
                ? "static_cast<void>(" + render_cpp1_expression(
                      std::string_view{declaration.body.source()}.substr(
                          declaration.body.source().find('=') + 1),
                      body_options) + ")"
                : uses_expression_statement_body(declaration) ||
                        is_assignment_operator(declaration)
                ? render_cpp1_expression(declaration.body, body_options)
                : is_list_expression(declaration.body) ||
                    (body_options.braced_return_list && is_braced_initializer(declaration.body))
                ? render_returned_initializer(declaration.body, body_options, body_options)
                : render_cpp1_expression(declaration.body, body_options);
            auto output = line_text{result + member_initializers + "{ "};
            output.append(std::move(prefix));
            const auto hoisted = take_try_hoists(body_options);
            if (is_assignment_operator(declaration)) {
                output += that_assignments + hoisted + body + "; return *this; }";
            }
            else if (uses_expression_statement_body(declaration)) {
                output += hoisted + body + "; }";
            }
            else {
                output += hoisted +
                    value_return_check(body_options, {declaration.symbol, text_key::part::body},
                                       body) +
                    (has_postconditions(declaration) && !returned_name(declaration.body).empty()
                        ? "cpp2_finally_presuccess.run(); " : "") +
                    "return " + body + "; }";
            }
            return output;
        }
        else if (is_pure_virtual(declaration)) {
            result += "= 0;";
        }
        else if (is_defaulted_comparison(declaration)) {
            result += "= default;";
        }
        else {
            result += member_initializers + (is_assignment_operator(declaration)
                ? " { " + that_assignments + "return *this; }" : " { }");
        }
        return result;
    }
    case declaration_kind::namespace_node: {
        auto result = line_text{namespace_head(declaration.name) + " {"};
        for (const auto& member : declaration.members) {
            result += "\n";
            result.append(render_declaration(member, expression_options));
        }
        result += "\n}";
        return result;
    }
    case declaration_kind::concept_declaration:
        return render_template_prefix(declaration, scopes) + render_constraint(declaration, scopes) +
            "concept " + render_name(declaration.name) + " = " +
            render_cpp1_expression(declaration.body, nonlocal_options(expression_options)) + ";";
    case declaration_kind::type: {
        const auto enclosing_scope = enclosing_type{&declaration, expression_options.enclosing_types};
        expression_options.enclosing_types = &enclosing_scope;
        const auto access_name = [](access_kind access, bool data_member) -> std::string_view {
            switch (access) {
            case access_kind::public_access: return "public";
            case access_kind::protected_access: return "protected";
            case access_kind::private_access: return "private";
            case access_kind::default_access: return data_member ? "private" : "public";
            }
            return data_member ? "private" : "public";
        };
        auto fields = line_text{};
        auto bases = std::string{};
        auto helpers = std::string{};
        auto current_access = std::string_view{"public"};
        // Separates a member so it begins on its source line: with newlines if
        // that is still ahead, else with a `#line` if it is after the previous
        // member's line. A written member shares the line the output is on; a
        // generated one, made by a metafunction or with the type's span, begins
        // a new line on its source line, with a `#line` back to it, except that a
        // generated data member on that line shares it. The type begins after
        // its base helpers, one per line.
        auto lines = lowering_detail::line_counter{declaration.span.begin.line +
            static_cast<std::uint32_t>(std::count_if(
                declaration.members.begin(), declaration.members.end(),
                [](const ir_declaration& member) { return !member.base_helper.empty(); }))};
        auto member_line = declaration.span.begin.line;
        const auto separate = [&](const ir_declaration& member, std::string_view same_line) {
            const auto line = lines.at_end(fields);
            const auto target = member.span.begin.line;
            const auto previous = std::exchange(member_line, std::max(member_line, target));
            const auto generated = declaration.is_generated || member.is_generated ||
                (member.span.begin.line == declaration.span.begin.line &&
                 member.span.begin.column == declaration.span.begin.column);
            if (target > line) {
                fields += std::string(target - line, '\n');
            }
            else if (target > previous || (generated && (target < line || same_line != " "))) {
                fields += "\n";
                fields.begin_line(target);
            }
            else {
                fields += target == line && !generated ? std::string_view{" "} : same_line;
            }
        };
        // A member type alias or `==` constant that a member's declaration names
        // is declared before that member, as is a member function that a
        // constant's value names, also in a function expression's body, and a
        // nested type that a member needs complete or its template parameter
        // defaults name is defined before it, each after the later ones it names.
        auto aliases = std::multimap<std::string, const ir_declaration*>{};
        auto nested_types = std::multimap<std::string, const ir_declaration*>{};
        auto functions = std::multimap<std::string, const ir_declaration*>{};
        for (const auto& member : declaration.members) {
            if (member.kind == declaration_kind::function) functions.emplace(member.name, &member);
            if (!member.alias.empty() && (member.kind == declaration_kind::type ||
                                          member.kind == declaration_kind::object) &&
                !is_alias_defined_out_of_line(declaration, member)) {
                aliases.emplace(member.name, &member);
            }
            if (member.kind == declaration_kind::type && member.alias.empty()) {
                nested_types.emplace(member.name, &member);
            }
        }
        auto order = std::vector<const ir_declaration*>{};
        auto placed = std::set<const ir_declaration*>{};
        // A nested type whose template head or template parameter defaults
        // name another needs it complete, and is placed after it and before
        // each member that names it.
        const auto head_names_nested = [&](const ir_declaration& member) {
            auto names = template_head_names(member);
            names.merge(template_default_names(member));
            return member.kind == declaration_kind::type && std::any_of(names.begin(),
                names.end(), [&](const auto& name) { return nested_types.contains(name); });
        };
        const auto place = [&](const auto& self, const ir_declaration& member) -> void {
            if (!placed.insert(&member).second) return;
            const auto level = ordering_level{member};
            const auto declared = member_declaration_names(member);
            for (const auto& name : declared) {
                for (auto [entry, last] = aliases.equal_range(name); entry != last; ++entry) {
                    self(self, *entry->second);
                }
                for (auto [entry, last] = nested_types.equal_range(name); entry != last; ++entry) {
                    if (head_names_nested(*entry->second)) self(self, *entry->second);
                }
                if (member.kind != declaration_kind::object || member.alias.empty()) continue;
                for (auto [entry, last] = functions.equal_range(name); entry != last; ++entry) {
                    self(self, *entry->second);
                }
            }
            auto complete = complete_type_names(member, declaration.name);
            if (member.kind == declaration_kind::type) complete.merge(template_head_names(member));
            complete.merge(template_default_names(member));
            // A constant's value, also one defined in a nested type, may name a
            // nested type's constant, `Inner::k`.
            if (member.kind == declaration_kind::object && !member.alias.empty()) {
                complete.insert(declared.begin(), declared.end());
            }
            // A type alias may name a nested type's member, `Inner::type`.
            if (member.kind == declaration_kind::type && !member.alias.empty()) {
                add_qualifiers(parse_type(member.alias), complete);
            }
            const auto add_constant_values = [&](const auto& inner,
                                                 const ir_declaration& type) -> void {
                for (const auto& value : type.members) {
                    if (value.kind == declaration_kind::object && !value.alias.empty() &&
                        !is_alias_defined_out_of_line(type, value)) {
                        add_identifiers(parse_expression_text(value.alias).tokens, complete);
                    }
                    if (value.kind == declaration_kind::type && value.alias.empty()) {
                        inner(inner, value);
                    }
                }
            };
            if (member.kind == declaration_kind::type && member.alias.empty()) {
                add_constant_values(add_constant_values, member);
            }
            // A type alias needs complete the types it holds.
            for (auto pending = std::vector<std::string>(complete.begin(), complete.end());
                 !pending.empty();) {
                const auto name = std::move(pending.back());
                pending.pop_back();
                for (auto [entry, last] = aliases.equal_range(name); entry != last; ++entry) {
                    if (entry->second->kind != declaration_kind::type) continue;
                    auto held = std::set<std::string>{};
                    add_held_type_names(parse_type(entry->second->alias), held);
                    for (const auto& other : held) {
                        if (complete.insert(other).second) pending.push_back(other);
                    }
                }
            }
            for (const auto& name : complete) {
                for (auto [entry, last] = nested_types.equal_range(name); entry != last; ++entry) {
                    self(self, *entry->second);
                }
            }
            order.push_back(&member);
        };
        for (const auto& member : declaration.members) place(place, member);
        // A nested type that an earlier member's declaration names, or the
        // helper base of one of its own data members, which precedes it, is
        // declared first, with its template parameter defaults.
        const auto helper_names = [](const ir_declaration& type) {
            return std::ranges::any_of(type.members, [&](const ir_declaration& member) {
                return !member.base_helper.empty() &&
                    member_declaration_names(member).contains(type.name);
            });
        };
        auto earlier_names = std::set<std::string>{};
        auto declared_first = std::set<const ir_declaration*>{};
        for (const auto* member : order) {
            if (member->kind == declaration_kind::type && member->alias.empty() &&
                (earlier_names.contains(member->name) || helper_names(*member))) {
                declared_first.insert(member);
                const auto member_access = access_name(member->access, false);
                if (member_access != current_access) {
                    fields += std::string{member_access} + ": ";
                    current_access = member_access;
                }
                fields += render_template_prefix(*member, scopes) + render_constraint(*member, scopes) +
                    "struct " + render_name(member->name) + "; ";
            }
            earlier_names.merge(member_declaration_names(*member));
        }
        const auto defined_after = nested_types_defined_after(declaration);
        const auto has_constructor = std::any_of(declaration.members.begin(),
            declaration.members.end(), [](const auto& member) { return is_constructor(member); });
        for (const auto* placed_member : order) {
            const auto& member = *placed_member;
            const auto is_defined_after = std::ranges::find(defined_after, &member) !=
                defined_after.end();
            if (is_defined_after && declared_first.contains(&member)) continue;
            if (member.kind == declaration_kind::object && member.name == "this") {
                bases += (bases.empty() ? " : public " : ", public ") +
                    render_cpp1_type(member.type);
                continue;
            }
            // A helper base compares as its member does, where the type has
            // defaulted comparisons. Each constructor of the type gives the
            // helper its member's default initializer, which may name the
            // type's members; without one, Cpp1's default constructor uses
            // the helper's own.
            if (!member.base_helper.empty()) {
                const auto compared = std::ranges::any_of(declaration.members, is_defaulted_comparison);
                const auto arguments = member.base_helper.find('<');
                const auto helper = std::string_view{member.base_helper}.substr(0, arguments);
                // Outside a template its bare name names no specialization.
                const auto type = arguments == std::string::npos ? member.type
                    : with_template_arguments(member.type, declaration.name,
                          parse_type(declaration.name + member.base_helper.substr(arguments)));
                helpers += render_template_prefix(declaration, scopes, false) + "struct " +
                    std::string{helper} + " { " +
                    render_cpp1_type_declaration(type, render_name(member.name)) +
                    (member.body.empty() || has_constructor ? "" : " " +
                        render_declared_initializer(member.body, type, expression_options)) +
                    (compared ? "; auto operator<=>(" + std::string{helper} +
                                    " const&) const = default; };\n"
                              : "; };\n");
                bases += (bases.empty() ? " : public " : ", public ") + member.base_helper;
            }
            const auto member_rendered = member.special_member !=
                ir_declaration::special_member_kind::none
                ? render_declaration(member, expression_options, members_mode) : line_text{};
            const auto member_access = access_name(member.access,
                member.kind == declaration_kind::object && member.alias.empty());
            // Each member begins on its line, after an access label when it changes.
            auto label = std::string{};
            if (member_access != current_access) {
                label = std::string{member_access} + ": ";
                current_access = member_access;
            }
            // Separates the member, which begins with `label`; a data member on
            // the source line of the previous one shares its line.
            const auto separator = [&] {
                separate(member, member.kind == declaration_kind::object ? " " : "\n");
                return label;
            };
            if (!member_rendered.empty()) {
                fields += separator();
                fields.append(member_rendered);
            }
            else if (member.kind == declaration_kind::function ||
                member.kind == declaration_kind::type ||
                member.kind == declaration_kind::concept_declaration ||
                member.kind == declaration_kind::namespace_node ||
                member.kind == declaration_kind::using_declaration) {
                fields += separator();
                if (is_defined_after) {
                    fields += render_template_prefix(member, scopes) + render_constraint(member, scopes) +
                        "struct " + render_name(member.name) + ";" +
                        render_deduction_guides(member, scopes);
                }
                else if (declared_first.contains(&member)) {
                    auto definition = member;
                    definition.is_type_member = false;
                    fields.append(render_declaration(definition, expression_options, members_mode));
                }
                else {
                    fields.append(render_declaration(member, expression_options, members_mode));
                }
            }
            else if (!member.base_helper.empty()) {
                fields += " " + label + "using " + member.base_helper + "::" + render_name(member.name) + ";";
            }
            else if (member.is_lazy) {
                fields += separator() + "static " +
                    render_lazy_declarator(member.type, render_name(member.name)) + ";";
            }
            else if (is_alias_defined_out_of_line(declaration, member)) {
                fields += separator() + render_template_prefix(member, scopes) +
                    render_constraint(member, scopes) + "static const " +
                    render_cpp1_type_declaration(member.type, render_name(member.name)) + ";";
            }
            else if (!member.alias.empty()) {
                fields += separator() + render_template_prefix(member, scopes) +
                    render_constraint(member, scopes) + "static constexpr " +
                    (member.type.is_wildcard()
                        ? std::string{"auto "} + render_name(member.name)
                        : render_cpp1_type_declaration(member.type, render_name(member.name))) +
                    " " +
                    render_declared_initializer(parsed_expression{member.alias}, member.type,
                        nonlocal_options(scopes == nullptr ? expression_options
                            : options_at(expression_options, scopes->inside(member.symbol)))) +
                    ";";
            }
            else {
                fields += separator() + (member.type.is_wildcard()
                    ? std::string{"auto "} + render_name(member.name)
                    : render_cpp1_type_declaration(member.type, render_name(member.name)));
                if (!member.body.empty() && !default_holds_incomplete(member, scopes,
                        expression_options.enclosing_types)) {
                    fields += " " + render_member_initializer(member.body, member.type,
                                                              expression_options);
                }
                fields += ";";
            }
        }
        // A nested type defined after its enclosing type names it qualified,
        // without its template parameter defaults.
        auto result = line_text{helpers +
            render_template_prefix(declaration, scopes, declaration.is_type_member && qualifier.empty()) +
            render_constraint(declaration, scopes) + "struct " + std::string{qualifier} +
            render_name(declaration.name) + (declaration.is_final ? " final" : "") + bases + " {"};
        result.append(std::move(fields));
        result += "\n};";
        if (qualifier.empty()) result += render_deduction_guides(declaration, scopes);
        return result;
    }
    case declaration_kind::object:
        if (declaration.scope != declaration_scope::function_scope &&
            declaration.scope != declaration_scope::type_scope) {
            expression_options.nonlocal = true;
        }
        if (!declaration.alias.empty()) {
            const auto storage = declaration.scope == declaration_scope::function_scope
                ? std::string{"constexpr "}
                : std::string{"inline constexpr "};
            const auto name = render_name(declaration.name);
            // The value is list-initialized, as an object's is, so a typed one
            // may call an explicit constructor and a list is never a comma.
            auto result = render_template_prefix(declaration, scopes) +
                render_constraint(declaration, scopes) + storage + (declaration.type.is_wildcard()
                    ? render_deduced_type(declaration.type) + " " + name
                    : render_cpp1_type_declaration(declaration.type, name)) +
                " " + render_declared_initializer(parsed_expression{declaration.alias}, declaration.type,
                                                  expression_options) + ";";
            if (const auto assertion = deduced_constraint_assertion(declaration.type, name);
                !assertion.empty()) {
                result += " " + assertion;
            }
            return result;
        }
    {
        const auto name = render_name(declaration.name);
        if (declaration.is_lazy) {
            return render_template_prefix(declaration, scopes) + render_constraint(declaration, scopes) +
                inline_prefix + render_lazy_declarator(declaration.type, name) +
                render_lazy_initializer(declaration.type, declaration.body, expression_options) +
                ";";
        }
        auto result = render_template_prefix(declaration, scopes) + render_constraint(declaration, scopes) +
            inline_prefix + (declaration.type.is_wildcard()
                ? render_deduced_type(declaration.type) + " " + name
                : render_cpp1_type_declaration(declaration.type, name)) +
            (declaration.body.empty() ? ";" : " " +
             render_declared_initializer(declaration.body, declaration.type, expression_options) +
             ";");
        if (const auto assertion = deduced_constraint_assertion(declaration.type, name);
            !assertion.empty()) {
            result += " " + assertion;
        }
        return result;
    }
    case declaration_kind::using_declaration:
        break;
    }
    return render_name(declaration.name);
}

// A rendered definition and the source line it begins on.
struct line_chunk final {
    std::uint32_t line = 0;
    line_text text;
    std::uint32_t end_line = 0;
    // The function or object a definition defines, or the namespace it opens.
    const ir_declaration* declaration = nullptr;
    // Whether it closes a namespace.
    bool closes = false;
};

// The out-of-line definitions of the member functions of `type` and its nested
// types, each at its own line, without the object aliases and functions
// defined early, or (`early`) only those; `heads` holds the template heads of the enclosing types,
// and `enclosing` each of them with its qualifier.
auto render_out_of_line_members(
    const ir_declaration& type, lowering_options expression_options,
    std::vector<line_chunk>& result, bool early = false, std::string heads = {},
    std::string qualifier = {},
    std::vector<std::pair<const ir_declaration*, std::string>> enclosing = {}) -> void {
    const auto in_template = !heads.empty();
    const auto* scopes = expression_options.scopes;
    heads += render_template_prefix(type, scopes, false) + render_constraint(type, scopes);
    const auto outer = qualifier;
    qualifier += render_name(type.name) + render_template_arguments(type) + "::";
    for (const auto* entry : out_of_line_order(type)) {
        const auto& member = *entry;
        const auto defined_early = expression_options.aliases_defined_early != nullptr &&
            expression_options.aliases_defined_early->contains(&member);
        if (member.kind == declaration_kind::type && member.alias.empty()) {
            enclosing.emplace_back(&type, qualifier);
            render_out_of_line_members(member, expression_options, result, early, heads,
                                       qualifier, enclosing);
            enclosing.pop_back();
        }
        else if (early != defined_early) {
            continue;
        }
        else if (is_defined_out_of_line(member, expression_options)) {
            result.push_back({member.span.begin.line,
                render_declaration(member, expression_options, member_mode::definition,
                                   qualifier, heads), member.span.end.line, &member});
        }
        else if (member.is_lazy || is_alias_defined_out_of_line(type, member)) {
            // The type's name is qualified, with its template arguments,
            // outside the type, as are the names of its nested types and type
            // aliases and those of the enclosing types.
            auto alias_type = member.type;
            if (!outer.empty() || !type.template_parameters.empty()) {
                qualify_name(alias_type, type.name,
                             parse_type(qualifier.substr(0, qualifier.size() - 2)), in_template);
            }
            for (const auto& nested : type.members) {
                if (nested.kind != declaration_kind::type) continue;
                qualify_name(alias_type, nested.name, parse_type(qualifier + nested.name),
                             in_template || !type.template_parameters.empty());
            }
            for (auto scope = enclosing.rbegin(); scope != enclosing.rend(); ++scope) {
                for (const auto& nested : scope->first->members) {
                    if (nested.kind != declaration_kind::type) continue;
                    qualify_name(alias_type, nested.name,
                                 parse_type(scope->second + nested.name), in_template);
                }
            }
            // The value's names are found where the member is declared.
            const auto member_options = scopes == nullptr ? expression_options
                : options_at(expression_options, scopes->inside(member.symbol));
            if (member.is_lazy) {
                result.push_back({member.span.begin.line,
                    heads + "inline " +
                    render_lazy_declarator(alias_type, qualifier + render_name(member.name)) +
                    render_lazy_initializer(alias_type, member.body,
                                            nonlocal_options(member_options)) + ";",
                    member.span.end.line});
                continue;
            }
            const auto declarator = render_cpp1_type_declaration(
                alias_type, qualifier + render_name(member.name));
            result.push_back({member.span.begin.line,
                heads + render_template_prefix(member, scopes) + render_constraint(member, scopes) +
                "inline constexpr " + declarator + " " +
                render_declared_initializer(parsed_expression{member.alias}, alias_type,
                                            nonlocal_options(member_options)) +
                ";", member.span.end.line, &member});
        }
    }
}

auto render_declaration(const ir_declaration& declaration,
                        lowering_options expression_options, member_mode mode,
                        std::string_view qualifier, std::string_view heads) -> line_text {
    const auto* scopes = expression_options.scopes;
    if (declaration.kind == declaration_kind::function && mode != member_mode::inline_body &&
        !is_defined_out_of_line(declaration, expression_options)) {
        mode = member_mode::inline_body;
    }
    const auto is_inline = expression_options.inline_definitions &&
        is_inline_in_header(declaration, mode, expression_options.lambda_head);
    // An out-of-line definition repeats the template heads of its enclosing types.
    auto result = line_text{mode == member_mode::definition ? std::string{heads} : std::string{}};
    result.append(
        render_declaration_without_postfix(declaration, expression_options, mode, qualifier));
    // Each statement takes the hoists of its `?` operands, and `?` appears nowhere else.
    assert(expression_options.try_hoists == nullptr ||
           expression_options.try_hoists->statements.empty());
    if (const auto postfix = postfix_counterpart(declaration)) {
        if (mode == member_mode::declaration) {
            result += "\n" + render_postfix_signature(*postfix, scopes) + ";";
            return result;
        }
        if (mode == member_mode::definition) {
            result += "\n\n" + std::string{heads} +
                render_postfix_signature(*postfix, scopes, qualifier, is_inline);
        }
        else {
            result += "\n" + render_postfix_signature(*postfix, scopes, {}, is_inline);
        }
        // One whose prefix form returns nothing applies it.
        const auto apply = postfix->name.substr(8) + postfix_operand(*postfix) + ";";
        result += function_return_type(*postfix) == "void"
            ? " { " + apply + " }"
            : " { auto ret = " + postfix_operand(*postfix) + "; " + apply + " return ret; }";
    }
    return result;
}

}

// `options` with the out parameters and deferred locals that the names in
// `text` find at its point, which are read through `.value()`.
auto with_wrapped_names(lowering_options options, const parsed_expression& text)
    -> lowering_options {
    if (options.scopes == nullptr || !options.point.valid()) return options;
    for (const auto& token : text.tree().tokens) {
        if (token.kind != expression_token_kind::identifier) continue;
        const auto* found = options.scopes->lookup(token.text, options.point);
        if (found == nullptr) continue;
        const auto* parameter = found->declared_parameter;
        const auto* statement = found->declaring_statement;
        const auto* local = statement != nullptr &&
                statement->is<statement::declaration_form>()
            ? &statement->as<statement::declaration_form>().declaration : nullptr;
        const auto out = found->kind == scope_model::entry_kind::parameter &&
            parameter != nullptr && parameter->passing == passing_style::out &&
            !is_this_parameter(*parameter);
        const auto deferred = local != nullptr && *local && !(*local)->is_alias &&
            (*local)->initializer.empty();
        if (!out && !deferred) continue;
        auto type = found->type.is_wildcard() ? std::string{out ? "" : "auto"}
                                              : render_cpp1_type(found->type);
        options.wrapped_parameters.push_back({token.text, std::move(type), out, found});
    }
    return options;
}

// `[captures](params) mutable -> R { body }` from the function declaration
// standing in for an unnamed function expression.
// A lambda directly inside a member function with `this` also captures `this`,
// which its members and UFCS calls of member functions use; any other name of
// the enclosing function must be captured with `$`.
auto render_function_expression(const ir_declaration& declaration,
                                const function_expression& expression,
                                lowering_options expression_options,
                                bool capture_this = false) -> line_text {
    // Captures are evaluated where the expression appears.
    const auto captures_options = expression_options.scopes == nullptr ? expression_options
        : options_at(expression_options, expression_options.scopes->outside(declaration.symbol));
    auto head = std::string{capture_this ? "[this" : "["};
    for (auto index = std::size_t{0}; index < expression.captures.size(); ++index) {
        const auto& capture = expression.captures[index];
        if (head.size() > 1) head += ", ";
        // A capture of a pack that the body does not expand is one element of
        // an expansion around the function expression.
        head += (capture.expanded ? capture_name(capture, captures_options) : capture.name) +
            " = " +
            render_cpp1_expression(capture.expression,
            text_options(with_wrapped_names(captures_options, capture.expression),
                         {declaration.symbol, text_key::part::capture,
                          static_cast<std::uint32_t>(index)}));
    }
    head += "]";
    expression_options.integer_captures.clear();
    for (const auto& capture : expression.captures) {
        if (expression_options.check_arithmetic &&
            is_known_integer(capture.expression, captures_options)) {
            expression_options.integer_captures.push_back(capture.name);
        }
    }
    // A lambda is implicitly constexpr, as upstream.
    if (const auto parameters = cpp1_template_parameters(declaration, expression_options.scopes, true); !parameters.empty()) {
        head += render_template_parameter_list(parameters);
    }
    // A `decltype(x)` in the signature or `requires` clause of a deferred local
    // or `out` parameter outside the lambda is its declared type.
    auto signature = declaration;
    for (auto& parameter : signature.parameters) {
        parameter.type = with_declared_types(std::move(parameter.type), captures_options);
    }
    signature.type = with_declared_types(std::move(signature.type), captures_options);
    head += "(" + render_function_parameters(signature, true, expression_options.scopes, true) + ")";
    // A call operator that may change a capture is `mutable`; a `==` function
    // expression's stays const.
    if (!expression.captures.empty() && !declaration.is_constexpr &&
        (expression_options.plan == nullptr ||
         !expression_options.plan->unchanged_captures.contains(declaration.symbol))) {
        head += " mutable";
    }
    expression_options.nonlocal = false;
    expression_options.lambda_head = head + " -> " + function_return_type(signature) +
        render_function_constraint(signature, expression_options.scopes,
            with_wrapped_names(captures_options, declaration.requires_clause).wrapped_parameters);
    return render_declaration(declaration, expression_options);
}

// A function expression's lambda, and the number of line breaks in its source.
struct rendered_lambda final {
    line_text text;
    std::uint32_t lines = 0;
};

// Replaces each identifier in `text` that names a function expression with
// its lambda, whose own function expressions are substituted in turn; `render`
// is called after the text around the name has been rendered. Literals and
// comments are copied unchanged, and each lambda is scanned once. The text
// follows the name with the line breaks the function expression spans, or
// pads them with blank lines after the line it ends, which the lambda's own
// lines, including its `#line` directives, replace. A line after a lambda, and
// the text after it on its line, that does not have the line it had in `text`
// begins with a `#line`, as does text after a `line_back_prefix` mark.
// `text` begins on source line `line`, or 0 if unknown.
auto substitute_function_expressions(const line_text& text,
    const std::function<std::optional<rendered_lambda>(const std::string&)>& render,
    std::uint32_t line = 0) -> line_text {
    auto result = line_text{};
    auto padding = std::size_t{0};
    // The line that the compiler counts at the end of `result`, and the one it
    // counts there in `text`, once a line is known.
    auto known = line != 0;
    auto actual = line;
    auto expected = line;
    const auto newlines = [](std::string_view value) {
        return static_cast<std::uint32_t>(std::count(value.begin(), value.end(), '\n'));
    };
    for (const auto& piece : text.pieces()) {
        auto position = std::size_t{0};
        if (piece.line != 0) {
            result.begin_line(piece.line, piece.end);
            known = true;
            actual = expected = piece.line;
            // The newline that ends the `#line` directive ends the padded line.
            for (; padding > 0 && position < piece.text.size() && piece.text[position] == '\n';
                 --padding) {
                ++position;
            }
            padding = 0;
        }
        const auto& source = piece.text;
        const auto resynchronize = [&] {
            if (known && actual != expected && position < source.size()) {
                result.begin_line(expected);
                actual = expected;
            }
        };
        while (position < source.size()) {
            if (source[position] == '\n' && padding > 0) {
                result += "\n";
                ++actual;
                ++expected;
                ++position;
                for (; padding > 0 && position < source.size() && source[position] == '\n';
                     --padding) {
                    ++position;
                    ++expected;
                }
                padding = 0;
                resynchronize();
                continue;
            }
            auto end = std::max(detail::lexeme_at(source, position).end, position);
            if (end == position && (std::isalpha(static_cast<unsigned char>(source[position])) ||
                                    source[position] == '_')) {
                end = position + 1;
                while (end < source.size() && detail::is_identifier_continue(source[end])) ++end;
                const auto name = std::string_view{source}.substr(position, end - position);
                const auto back = name.starts_with(line_back_prefix);
                if (back || name.starts_with(line_ahead_prefix)) {
                    // The mark and the space that separates it.
                    auto lines = std::uint32_t{0};
                    std::from_chars(name.data() + (back ? line_back_prefix : line_ahead_prefix).size(),
                                    name.data() + name.size(), lines);
                    position = end;
                    if (result.tail().ends_with(' ')) result.tail().pop_back();
                    else if (position < source.size() && source[position] == ' ') ++position;
                    if (known && back && lines < expected) {
                        expected -= lines;
                        result += "\n";
                        result.begin_line(expected);
                        actual = expected;
                    }
                    else if (known && !back) {
                        expected += lines;
                    }
                    continue;
                }
                if (const auto found = render(source.substr(position, end - position))) {
                    // `x[[]...]` would begin an attribute.
                    const auto& tail = result.tail();
                    const auto previous = tail.find_last_not_of(" \t\n");
                    const auto subscript = previous != std::string::npos && tail[previous] == '[';
                    auto lambda = substitute_function_expressions(found->text, render,
                                                                  known ? actual : 0);
                    for (const auto& lambda_piece : lambda.pieces()) {
                        if (lambda_piece.line != 0) actual = lambda_piece.line;
                        actual += newlines(lambda_piece.text);
                    }
                    if (subscript) result += "(";
                    result.append(std::move(lambda));
                    if (subscript) result += ")";
                    position = end;
                    auto covered = found->lines;
                    for (; covered > 0 && position < source.size() && source[position] == '\n';
                         --covered) {
                        ++position;
                        ++expected;
                    }
                    padding += covered;
                    // The text after the lambda on its line keeps its line.
                    const auto line_end = source.find('\n', position);
                    if (known && actual != expected &&
                        source.find_first_not_of(" \t", position) < line_end) {
                        result += "\n";
                        result.begin_line(expected);
                        actual = expected;
                    }
                    continue;
                }
            }
            if (end == position) ++end;
            const auto copied = std::string_view{source}.substr(position, end - position);
            result += copied;
            actual += newlines(copied);
            expected += newlines(copied);
            position = end;
            if (copied == "\n") resynchronize();
        }
    }
    return result;
}

// Names that Cpp1 lines declare as types, namespaces or concepts, or bring in
// with a using-declaration: `struct X`, `class X`, `union X`, `enum (class) X`,
// `using X =`, `namespace X`, `concept X`, `using a::X;` and `typedef ... X;`.
// A qualified `struct a::X` declares nothing new, and only a header declares
// what `std` holds.
auto cpp1_declared_names(const source_text& source) -> std::set<std::string> {
    auto result = std::set<std::string>{};
    // The words of the Cpp1 lines; a declaration may span lines.
    auto words = std::vector<std::string_view>{};
    for (const auto& line : source.lines()) {
        if (line.category != source_category::cpp1) {
            words.emplace_back(";");
            continue;
        }
        const auto text = std::string_view{line.text};
        for (auto position = std::size_t{0}; position < text.size();) {
            const auto value = text[position];
            if (std::isalpha(static_cast<unsigned char>(value)) || value == '_') {
                auto end = position + 1;
                while (end < text.size() &&
                       (std::isalnum(static_cast<unsigned char>(text[end])) || text[end] == '_')) {
                    ++end;
                }
                words.push_back(text.substr(position, end - position));
                position = end;
            }
            else if (text.substr(position, 2) == "::") {
                words.emplace_back("::");
                position += 2;
            }
            else {
                if (value == '=') words.emplace_back("=");
                if (value == ';') words.emplace_back(";");
                ++position;
            }
        }
    }
    for (auto index = std::size_t{0}; index + 1 < words.size(); ++index) {
        const auto word = words[index];
        if (word == "struct" || word == "class" || word == "union" || word == "enum") {
            auto name = index + 1;
            if (word == "enum" && (words[name] == "class" || words[name] == "struct")) ++name;
            if (name < words.size() && words[name] != "=" &&
                (name + 1 == words.size() || words[name + 1] != "::")) {
                result.emplace(words[name]);
            }
        }
        else if (word == "using" && index + 2 < words.size() && words[index + 2] == "=") {
            result.emplace(words[index + 1]);
        }
        else if (word == "namespace" || word == "concept") {
            if (words[index + 1] != "=" && words[index + 1] != ";") {
                result.emplace(words[index + 1]);
            }
        }
        else if (word == "using" || word == "typedef") {
            auto end = index + 1;
            while (end < words.size() && words[end] != ";" && words[end] != "=") ++end;
            if (end < words.size() && words[end] == ";") result.emplace(words[end - 1]);
        }
    }
    result.erase("std");
    return result;
}

// The leading lines of a module unit: an optional global module fragment
// (`module;` and preprocessor lines), the module declaration, and the imports
// that follow it. Generated includes go in the global module fragment, and
// generated declarations after the prologue.
struct module_prologue final {
    // The first line after `module;`, or the module declaration without one.
    std::size_t fragment_begin = 0;
    std::size_t end = 0;
};

// The header that an include line names when the line begins with its `#`,
// so that moving or dropping the line moves or drops no comment, else empty.
auto whole_include_header(std::string_view text) -> std::string {
    const auto begin = std::min(text.find_first_not_of(" \t"), text.size());
    return text.substr(begin).starts_with('#') ? include_header(text) : std::string{};
}

auto find_module_prologue(const source_text& source) -> std::optional<module_prologue> {
    const auto& lines = source.lines();
    const auto text_at = [&](std::size_t index) {
        auto view = std::string_view{lines[index].text};
        while (!view.empty() && (view.front() == ' ' || view.front() == '\t')) view.remove_prefix(1);
        return view;
    };
    const auto skippable = [&](std::size_t index) {
        return lines[index].category == source_category::empty ||
            lines[index].category == source_category::comment;
    };
    const auto is_declaration = [&](std::size_t index) {
        const auto view = text_at(index);
        return lines[index].category == source_category::cpp1 && view != "module;" &&
            (view.starts_with("module ") || view.starts_with("export module "));
    };
    auto index = std::size_t{0};
    while (index < lines.size() && skippable(index)) ++index;
    if (index == lines.size()) return std::nullopt;
    auto result = module_prologue{};
    if (lines[index].category == source_category::cpp1 && text_at(index) == "module;") {
        result.fragment_begin = ++index;
        while (index < lines.size() &&
               (skippable(index) || lines[index].category == source_category::preprocessor)) {
            ++index;
        }
        if (index == lines.size() || !is_declaration(index)) return std::nullopt;
    }
    else if (is_declaration(index)) {
        result.fragment_begin = index;
    }
    else {
        return std::nullopt;
    }
    result.end = ++index;
    while (index < lines.size() &&
           (skippable(index) || lines[index].category == source_category::import ||
            (lines[index].category == source_category::cpp1 &&
             text_at(index).starts_with("export import ")))) {
        if (!skippable(index)) result.end = index + 1;
        ++index;
    }
    return result;
}

auto emit_cpp1(const ir_program& input, const source_text& source,
               const token_list& tokens, const translation_options& options,
               const initialization_plan& plan) -> emit_result {
    return emit_cpp1(input, scope_model{input}, source, tokens, options, plan);
}

namespace {

auto emit_program(const ir_program& input, const scope_model& scopes, const source_text& source,
                  const token_list& tokens, const translation_options& options,
                  const initialization_plan& plan) -> emit_result {
    // As upstream, a file without Cpp2 passes through unchanged, but that an
    // `#include "x.h2"` includes `x.h`.
    if (!source.has_cpp2() && options.standard_library == standard_library_mode::inferred) {
        auto result = emit_result{source.data(), {}};
        for (auto index = source.lines().size(); index-- > 0;) {
            const auto& line = source.lines()[index];
            if (line.category != source_category::preprocessor || continues_line(source, index)) {
                continue;
            }
            result.cpp1.replace(source.line_starts()[index], line.text.size(),
                                lowering_detail::cpp1_include_line(line.text));
        }
        for (std::uint32_t line = 1; line <= source.lines().size(); ++line) {
            result.source_map.push_back({{line, 1}, {line, 1}});
        }
        return result;
    }
    // Function expressions are rendered where they are used, not as declarations.
    auto program = ir_program{};
    auto lambda_declarations = std::vector<const ir_declaration*>{};
    for (const auto& declaration : input.declarations) {
        if (is_function_expression_name(declaration.name)) {
            lambda_declarations.push_back(&declaration);
        }
        else {
            program.declarations.push_back(declaration);
        }
    }
    const auto alias_types_scope = program_alias_types_scope{program};
    auto aliases_scope = program_aliases_scope{program, lambda_declarations};
    const auto guides_scope = cpp1_guides_scope{source};
    auto expression_options = lowering_options{};
    const auto checks_scope = runtime_checks_scope{{
        .division_by_zero = options.check_division_by_zero, .subscripts = options.check_subscripts,
        .null_dereference = options.check_null_dereference,
        .comparisons = options.check_comparisons}};
    expression_options.inline_definitions = !options.header_guard.empty();
    expression_options.experiments = options.experiments;
    const auto program_experiments = experiments_scope{options.experiments};
    auto try_hoists = try_hoisting{};
    if (options.experiments.enabled("try-operator")) expression_options.try_hoists = &try_hoists;
    expression_options.check_arithmetic = options.experiments.enabled("checked-arithmetic");
    expression_options.plan = &plan;
    expression_options.scopes = &scopes;
    auto capture_free_lambdas = std::set<std::string, std::less<>>{};
    expression_options.capture_free_lambdas = &capture_free_lambdas;
    auto output = lowering_detail::output_builder{options.source_path};
    const auto prologue = find_module_prologue(source);
    if (prologue) output.add_raw("module;\n");
    const auto all_std = options.standard_library != standard_library_mode::inferred;
    if (source.has_cpp2() || all_std) {
        if (options.emit_version_info) {
            output.add_raw("// Generated by cppfrontier " CPPFRONTIER_VERSION "\n");
        }
        if (!options.header_guard.empty()) {
            output.add_raw("#ifndef " + options.header_guard + "\n#define " +
                           options.header_guard + "\n\n");
        }
        if (options.standard_library == standard_library_mode::include_all) {
            output.add_raw("#define CPP2_INCLUDE_STD         Yes\n");
        }
        else if (options.standard_library == standard_library_mode::import_all) {
            output.add_raw("#define CPP2_IMPORT_STD          Yes\n");
        }
        if (!options.exceptions) output.add_raw("#define CPP2_NO_EXCEPTIONS       Yes\n");
        if (!options.rtti) output.add_raw("#define CPP2_NO_RTTI             Yes\n");
    }
    // The generated includes, after the Cpp1 headers the source includes first.
    auto generated_includes = std::vector<std::string>{};
    const auto add_include = [&](std::string header) {
        generated_includes.push_back(std::move(header));
    };
    const auto uses_metaclass = [&](std::string_view name) {
        const auto uses = [&](const auto& self, const ir_declaration& declaration) -> bool {
            return std::find(declaration.metaclasses.begin(), declaration.metaclasses.end(),
                             name) != declaration.metaclasses.end() ||
                std::any_of(declaration.members.begin(), declaration.members.end(),
                            [&](const ir_declaration& member) { return self(self, member); });
        };
        return std::any_of(program.declarations.begin(), program.declarations.end(),
                           [&](const ir_declaration& declaration) {
                               return uses(uses, declaration);
                           });
    };
    // As upstream, the headers that metafunctions need come before cpp2util.h.
    for (const auto& include : autodiff_includes(program.declarations)) add_include(include);
    if (uses_metaclass("regex")) add_include("\"cpp2regex.h\"");
    if (source.has_cpp2() || all_std) add_include("\"cpp2util.h\"");
    if (options.experiments.enabled("newtype") && uses_metaclass("unit")) {
        add_include("\"cpp2units.h\"");
    }
    // Every mention of a lazy object reads it through `.value()`.
    auto lazy_objects = std::vector<lazy_object>{};
    if (options.experiments.enabled("lazy")) {
        ir_detail::visit_declarations(program.declarations, [&](const ir_declaration& declaration) {
            if (declaration.is_lazy) lazy_objects.push_back({declaration.name, declaration.symbol});
        });
        if (!lazy_objects.empty()) add_include("\"cpp2lazy.h\"");
    }
    const auto lazy_scope = lazy_objects_scope{std::move(lazy_objects)};
    if (!all_std) {
        for (const auto& include : standard_include_directives(source, tokens, options)) {
            add_include(include);
        }
    }
    // As upstream, the source's leading `#include` lines of Cpp1 headers, up
    // to its first other line but empty and comment lines, come before the
    // generated ones, so that they precede the runtime's `import std.compat;`.
    auto leading_end = std::size_t{0};
    if (source.has_cpp2() || all_std) {
        for (; leading_end < source.lines().size(); ++leading_end) {
            const auto& line = source.lines()[leading_end];
            if (line.category == source_category::empty ||
                line.category == source_category::comment) {
                continue;
            }
            const auto header = whole_include_header(line.text);
            if (line.category != source_category::preprocessor || header.empty() ||
                header.ends_with(".h2\"") || continues_line(source, leading_end + 1)) {
                break;
            }
            if (std::ranges::find(generated_includes, header) == generated_includes.end()) {
                output.add_line(static_cast<std::uint32_t>(leading_end + 1), line.text);
            }
        }
    }
    for (const auto& include : generated_includes) output.add_include(include);

    // Phases follow upstream: type declarations, then type definitions and
    // function declarations in source order, then function definitions.
    // Trailing Cpp1 text follows the third.
    auto function_names = std::set<std::string>{};
    auto type_names = std::set<std::string>{};
    auto concept_names = std::set<std::string>{};
    auto collect_names = [&](const auto& self, const ir_declaration& declaration) -> void {
        // A using-declaration names a namespace member, not a member function.
        if (declaration.kind == declaration_kind::function &&
            declaration.scope != declaration_scope::type_scope) {
            function_names.insert(declaration.name);
        }
        if (declaration.kind == declaration_kind::type ||
            declaration.kind == declaration_kind::concept_declaration) {
            type_names.insert(declaration.name);
        }
        if (declaration.kind == declaration_kind::concept_declaration) {
            concept_names.insert(declaration.name);
        }
        if (declaration.kind != declaration_kind::namespace_node &&
            declaration.kind != declaration_kind::type) {
            return;
        }
        for (const auto& member : declaration.members) self(self, member);
    };
    for (const auto& declaration : program.declarations) collect_names(collect_names, declaration);
    // The inline namespace of the named return structs of namespace functions.
    const auto file_tag = file_name_tag(options.source_path);
    const auto returns_space = file_tag.empty() ? std::string{} : "cpp2_returns_" + file_tag;
    auto function_declaration = [&](const ir_declaration& declaration) {
        const auto postfix = postfix_counterpart(declaration);
        return render_named_return_struct(declaration, false, {}, returns_space) +
            render_template_prefix(declaration, &scopes) +
            nodiscard_prefix(declaration) +
            (declaration.is_constexpr || !declaration.alias.empty() ? "constexpr " : "") +
            render_function_signature(declaration, true, {}, &scopes) +
            render_function_constraint(declaration, &scopes) + ";" +
            (postfix ? "\n" + render_postfix_signature(*postfix, &scopes) + ";" : std::string{});
    };
    // Function declarations whose signatures name no Cpp2 type or concept,
    // namespace-scope object, namespace alias, using-declaration, function that
    // is not hoisted, or anything Cpp1 lines declare or may declare, and that
    // follow no using-directive emitted in place, are hoisted ahead of all type
    // definitions; the rest wait in source order for the names they may need.
    auto unhoisted_names = cpp1_declared_names(source);
    // The first line of a using-directive emitted in place, `using namespace n;`
    // or `using n::_;`, and the innermost namespace that each, or a namespace
    // alias, names.
    auto directive_line = std::numeric_limits<std::uint32_t>::max();
    auto directive_namespaces = std::set<std::string>{};
    // The Cpp1 `using namespace n;` lines outside Cpp1 brackets, in order,
    // with their directives.
    auto cpp1_directive_lines = std::vector<std::pair<std::uint32_t, std::string>>{};
    const auto add_directive_namespace = [&](std::string_view target) {
        const auto separator = target.rfind("::");
        auto name = separator == std::string_view::npos ? target : target.substr(separator + 2);
        // A namespace's name omits the `__identifier__` that may spell it.
        if (constexpr auto escape = std::string_view{"__identifier__"};
            name.starts_with(escape) && name.size() > escape.size()) {
            name.remove_prefix(escape.size());
        }
        directive_namespaces.emplace(name);
    };
    for (std::size_t index = 0; index < source.lines().size(); ++index) {
        const auto& line = source.lines()[index];
        auto text = std::string_view{line.text};
        text.remove_prefix(std::min(text.size(), text.find_first_not_of(" \t")));
        if (line.category != source_category::cpp1 || !text.starts_with("using")) continue;
        text.remove_prefix(5);
        const auto blank = text.find_first_not_of(" \t");
        if (blank != 0 && blank != std::string_view::npos &&
            text.substr(blank).starts_with("namespace")) {
            directive_line = std::min(directive_line, static_cast<std::uint32_t>(index + 1));
            text.remove_prefix(blank + 9);
            text.remove_prefix(std::min(text.size(), text.find_first_not_of(" \t")));
            const auto target = text.substr(0, text.find_first_of(" \t;"));
            add_directive_namespace(target);
            if (!line.nested) {
                cpp1_directive_lines.emplace_back(static_cast<std::uint32_t>(index + 1),
                                                  "using namespace " + std::string{target} + ";");
            }
        }
    }
    // The names that using-declarations declare, the namespace-scope
    // using-directives `using n::_;` and the namespace aliases.
    auto using_names = std::set<std::string>{};
    auto cpp2_directives = std::vector<const ir_declaration*>{};
    auto namespace_aliases = std::set<std::string>{};
    const auto collect_hoisting_limits = [&](const auto& self,
                                             const ir_declaration& declaration) -> void {
        if (declaration.kind == declaration_kind::using_declaration) {
            const auto last = using_declared_name(declaration);
            if (last == "_") {
                cpp2_directives.push_back(&declaration);
                const auto& target = declaration.using_name;
                add_directive_namespace(std::string_view{target}.substr(0, target.size() - 3));
            }
            else {
                unhoisted_names.insert(last);
                using_names.insert(last);
            }
        }
        if (declaration.kind == declaration_kind::object) unhoisted_names.insert(declaration.name);
        if (declaration.kind != declaration_kind::namespace_node) return;
        // A namespace alias, like a using-directive, needs its namespace declared.
        if (!declaration.alias.empty()) {
            unhoisted_names.insert(declaration.name);
            namespace_aliases.insert(declaration.name);
            add_directive_namespace(declaration.alias);
        }
        for (const auto& member : declaration.members) self(self, member);
    };
    for (const auto& declaration : program.declarations) {
        collect_hoisting_limits(collect_hoisting_limits, declaration);
    }
    auto is_namespace = [](const ir_declaration& declaration) {
        return declaration.kind == declaration_kind::namespace_node && declaration.alias.empty();
    };
    // A declaration may name what a Cpp1 line or directive after the leading
    // lines declares or includes: one naming, by its first part, a word of
    // such a line before it other than `std`, which only a header may
    // declare, or after an `#include` or import there any name but its own
    // parameters' and those of Cpp2 and the runtime, stays in source order.
    // Each word with the lines that hold it, in order. A line that names a
    // macro holds the words of its definition too, which it may declare; a
    // Cpp1 line that names a macro pasting tokens, `n##_t`, may declare any
    // name, as an `#include` may.
    auto cpp1_words = std::map<std::string, std::vector<std::uint32_t>, std::less<>>{};
    auto include_lines = std::vector<std::uint32_t>{};
    // The Cpp1 lines and directives after the leading lines, in order.
    auto cpp1_lines = std::vector<std::uint32_t>{};
    auto macro_words = std::map<std::string, std::vector<std::string>, std::less<>>{};
    // Each operator function name, `operator+` or `operator""_km`, with the
    // last of those lines that may declare it.
    auto cpp1_operator_lines = std::map<std::string, std::uint32_t, std::less<>>{};
    auto pasting_macros = std::set<std::string, std::less<>>{};
    for (std::size_t index = 0; index < source.lines().size(); ++index) {
        if (directive_name(source, index) != "define") continue;
        auto text = directive_text(source, index);
        text.remove_prefix(text.find("define") + 6);
        text.remove_prefix(std::min(text.size(), text.find_first_not_of(" \t")));
        auto end = std::size_t{0};
        while (end < text.size() && detail::is_identifier_continue(text[end])) ++end;
        if (end == 0) continue;
        const auto name = std::string{text.substr(0, end)};
        auto& words = macro_words[name];
        for (auto line = index;; ++line) {
            const auto definition =
                line == index ? text.substr(end) : std::string_view{source.lines()[line].text};
            detail::for_each_word(definition,
                                  [&](std::string_view word) { words.emplace_back(word); });
            if (definition.find("##") != std::string_view::npos) pasting_macros.insert(name);
            if (!continues_line(source, line + 1)) break;
        }
    }
    // Adds to `names` the words of the definitions of the macros it holds,
    // through the macros those name, as a declaration naming a macro names them.
    const auto add_macro_words = [&](std::set<std::string>& names) {
        for (auto pending = std::vector<std::string>(names.begin(), names.end());
             !pending.empty();) {
            const auto macro = macro_words.find(pending.back());
            pending.pop_back();
            if (macro == macro_words.end()) continue;
            for (const auto& word : macro->second) {
                if (names.insert(word).second) pending.push_back(word);
            }
        }
    };
    for (auto index = prologue ? prologue->end : code_begin_index(source);
         index < source.lines().size(); ++index) {
        const auto& line = source.lines()[index];
        const auto number = static_cast<std::uint32_t>(index + 1);
        if (line.category != source_category::cpp1 &&
            line.category != source_category::preprocessor &&
            line.category != source_category::import) {
            continue;
        }
        cpp1_lines.push_back(number);
        if (line.category == source_category::import || !include_header(line.text).empty()) {
            include_lines.push_back(number);
        }
        auto expanded = std::set<std::string_view>{};
        auto pastes = false;
        const auto add = [&](const auto& self, std::string_view word) -> void {
            auto& lines = cpp1_words[std::string{word}];
            if (lines.empty() || lines.back() != number) lines.push_back(number);
            const auto macro = macro_words.find(word);
            if (macro == macro_words.end() || !expanded.insert(macro->first).second) return;
            pastes = pastes || pasting_macros.contains(word);
            for (const auto& inner : macro->second) self(self, inner);
        };
        detail::for_each_word(line.text, [&](std::string_view word) { add(add, word); });
        detail::for_each_operator_name(line.text, [&](std::string name) {
            cpp1_operator_lines[std::move(name)] = number;
        });
        if (pastes && line.category == source_category::cpp1) include_lines.push_back(number);
    }
    auto cpp2_names = std::set<std::string>{"cpp2"};
    ir_detail::visit_declarations(program.declarations, [&](const ir_declaration& declaration) {
        cpp2_names.insert(declaration.kind == declaration_kind::using_declaration
            ? using_declared_name(declaration) : declaration.name);
    });
    // Whether `names`, the first parts of the names a declaration at `line`
    // uses other than its own parameters `own`, may be what a Cpp1 line declares.
    const auto names_cpp1 = [&](std::uint32_t line, const std::set<std::string>& names,
                                const std::set<std::string>& own) {
        return std::any_of(names.begin(), names.end(), [&](const auto& name) {
            if (cpp2_names.contains(name) || own.contains(name) || is_cpp1_reserved_name(name) ||
                is_fundamental_type_keyword(name)) {
                return false;
            }
            const auto word = cpp1_words.find(name);
            return (!include_lines.empty() && line > include_lines.front()) ||
                (name != "std" && word != cpp1_words.end() && word->second.front() < line);
        });
    };
    const auto signature_names_cpp1 = [&](const ir_declaration& declaration) {
        auto own = std::set<std::string>{};
        for (const auto& parameter : declaration.template_parameters) own.insert(parameter.name);
        for (const auto& parameter : declaration.parameters) own.insert(parameter.name);
        for (const auto& named : declaration.named_returns) own.insert(named.value.name);
        return names_cpp1(declaration.span.begin.line, signature_names(declaration, true), own);
    };
    // A namespace-scope using-directive is emitted before every declaration, so
    // that each in its namespace finds the names it makes visible, unless it
    // names a namespace alias or what a Cpp1 line after the leading lines may
    // declare; then it stays in place.
    auto early_directives = std::set<const ir_declaration*>{};
    for (const auto* directive : cpp2_directives) {
        auto names = std::set<std::string>{};
        auto target = std::string_view{directive->using_name};
        for (target.remove_suffix(3); !target.empty();) {
            const auto separator = target.find("::");
            auto name = target.substr(0, separator);
            if (constexpr auto escape = std::string_view{"__identifier__"};
                name.starts_with(escape) && name.size() > escape.size()) {
                name.remove_prefix(escape.size());
            }
            if (!name.empty()) names.emplace(name);
            target.remove_prefix(separator == std::string_view::npos ? target.size() : separator + 2);
        }
        const auto line = directive->span.begin.line;
        const auto names_alias = std::ranges::any_of(names,
            [&](const auto& name) { return namespace_aliases.contains(name); });
        if (names_alias || names_cpp1(line, names, {})) {
            directive_line = std::min(directive_line, line);
        }
        else {
            early_directives.insert(directive);
        }
    }
    // Each name of a function that is not hoisted becomes unhoisted in turn,
    // with the functions whose signatures name it.
    auto hoisted = std::set<const ir_declaration*>{};
    {
        auto waiting = std::multimap<std::string, const ir_declaration*>{};
        auto unhoisted = std::vector<std::string>{};
        // A function expression, as in a default argument, may name anything
        // declared before it.
        const auto names_late = [&](const std::set<std::string>& used) {
            return std::any_of(used.begin(), used.end(), [&](const auto& name) {
                return type_names.contains(name) || unhoisted_names.contains(name) ||
                    is_function_expression_name(name);
            });
        };
        // A signature naming a function declared after it waits for that
        // declaration, and one naming a constexpr function, which it may
        // evaluate, for that function's definition.
        auto last_function_at = std::map<std::string, std::pair<std::uint32_t, std::uint32_t>>{};
        auto constexpr_functions = std::set<std::string>{};
        ir_detail::visit_declarations(program.declarations, [&](const ir_declaration& declaration) {
            if (declaration.kind != declaration_kind::function) return;
            auto& last = last_function_at[declaration.name];
            last = std::max(last, std::pair{declaration.span.begin.line, declaration.span.begin.column});
            if (declaration.is_constexpr) constexpr_functions.insert(declaration.name);
        });
        const auto names_later_function = [&](const ir_declaration& declaration,
                                              const std::set<std::string>& used) {
            const auto begin = std::pair{declaration.span.begin.line, declaration.span.begin.column};
            return std::any_of(used.begin(), used.end(), [&](const auto& name) {
                const auto found = last_function_at.find(name);
                return constexpr_functions.contains(name) ||
                    (found != last_function_at.end() && found->second > begin);
            });
        };
        const auto collect = [&](const auto& self, const ir_declaration& declaration) -> void {
            if (declaration.kind == declaration_kind::function) {
                auto used = signature_names(declaration);
                add_macro_words(used);
                if (declaration.span.begin.line > directive_line || names_late(used) ||
                    names_later_function(declaration, used) || signature_names_cpp1(declaration)) {
                    unhoisted.push_back(declaration.name);
                    return;
                }
                hoisted.insert(&declaration);
                for (const auto& name : used) waiting.emplace(name, &declaration);
            }
            if (!is_namespace(declaration)) return;
            for (const auto& member : declaration.members) self(self, member);
        };
        for (const auto& declaration : program.declarations) collect(collect, declaration);
        while (!unhoisted.empty()) {
            const auto name = std::move(unhoisted.back());
            unhoisted.pop_back();
            if (!unhoisted_names.insert(name).second) continue;
            for (auto [entry, last] = waiting.equal_range(name); entry != last; ++entry) {
                if (hoisted.erase(entry->second) != 0) unhoisted.push_back(entry->second->name);
            }
        }
    }
    auto is_hoisted_function = [&](const ir_declaration& declaration) {
        return hoisted.contains(&declaration);
    };
    // A using-declaration of a Cpp2 function must follow the function's
    // declarations: it is declared in place, after the functions of that name
    // that its text moves ahead, when each is then declared, else
    // (`late_usings`) after every declaration.
    auto is_function_using = [&](const ir_declaration& declaration) {
        return declaration.kind == declaration_kind::using_declaration &&
            function_names.contains(using_declared_name(declaration));
    };
    auto unhoisted_functions = std::multimap<std::string, const ir_declaration*>{};
    ir_detail::visit_declarations(program.declarations, [&](const ir_declaration& declaration) {
        if (declaration.kind == declaration_kind::function &&
            declaration.scope != declaration_scope::type_scope && !hoisted.contains(&declaration)) {
            unhoisted_functions.emplace(declaration.name, &declaration);
        }
    });
    auto late_usings = std::set<const ir_declaration*>{};
    // The namespaces enclosing each using-declaration of a function.
    auto using_paths = std::map<const ir_declaration*, std::vector<const ir_declaration*>>{};
    {
        auto path = std::vector<const ir_declaration*>{};
        const auto collect = [&](const auto& self, const ir_declaration& declaration) -> void {
            if (is_function_using(declaration)) using_paths[&declaration] = path;
            if (declaration.kind != declaration_kind::namespace_node || !declaration.alias.empty()) {
                return;
            }
            path.push_back(&declaration);
            for (const auto& member : declaration.members) self(self, member);
            path.pop_back();
        };
        for (const auto& declaration : program.declarations) collect(collect, declaration);
    }
    // Those that wait, in their namespaces, with their text.
    struct waiting_using final {
        const ir_declaration* declaration = nullptr;
        std::vector<const ir_declaration*> path;
        line_text text;
    };
    auto waiting_usings = std::list<waiting_using>{};
    auto contains = [&](const auto& self, const ir_declaration& declaration,
                        const auto& predicate) -> bool {
        if (predicate(declaration)) return true;
        if (!is_namespace(declaration)) return false;
        return std::any_of(declaration.members.begin(), declaration.members.end(),
            [&](const auto& member) { return self(self, member, predicate); });
    };
    auto is_type = [](const ir_declaration& declaration) {
        return declaration.kind == declaration_kind::type && declaration.alias.empty();
    };
    // Concepts are emitted with the type declarations, which may use them as
    // template parameter constraints.
    auto is_concept = [](const ir_declaration& declaration) {
        return declaration.kind == declaration_kind::concept_declaration;
    };
    // The identifier tokens by position, for the names in a declaration's text.
    auto identifiers = std::vector<const token*>{};
    for (const auto& value : tokens) {
        if (value.kind == token_kind::identifier) identifiers.push_back(&value);
    }
    const auto at = [](source_position value) { return std::pair{value.line, value.column}; };
    std::stable_sort(identifiers.begin(), identifiers.end(), [&](const auto* left, const auto* right) {
        return at(left->span.begin) < at(right->span.begin);
    });
    // The identifiers that name a parameter, template parameter or local,
    // which no declaration outside the one that declares it can be.
    auto local_identifiers = std::set<const token*>{};
    for (const auto* value : identifiers) {
        if (value->text.find("::") != std::string::npos) continue;
        const auto* found = scopes.lookup(value->text, scopes.at(value->span.begin));
        if (found != nullptr &&
            (found->declaring_statement != nullptr || found->declared_parameter != nullptr ||
             found->kind == scope_model::entry_kind::template_parameter)) {
            local_identifiers.insert(value);
        }
    }
    // The end of the source text of `declaration`. A generated declaration's
    // span runs from its origin to the end of that line, whose source tokens
    // are not its text.
    const auto source_end = [&](const ir_declaration& declaration) {
        return at(declaration.is_generated ? declaration.span.begin : declaration.span.end);
    };
    auto source_tokens = std::vector<const token*>{};
    for (const auto& value : tokens) source_tokens.push_back(&value);
    std::stable_sort(source_tokens.begin(), source_tokens.end(),
        [&](const auto* left, const auto* right) {
            return at(left->span.begin) < at(right->span.begin);
        });
    // The operator functions that the source of `declaration` may call: one
    // for each operator token and written operator name, `operator[]` for a `[`, `operator()` for a `(`
    // after an operand, `operator==` also for `!=`, `operator<=>` also for
    // each relation, and for a range `for` the `begin`, `end` and iterator
    // operators it calls. With `declared`, the `==` or `:=` that declares a
    // constant or constexpr function, its first outside brackets, is not one.
    const auto called_operators = [&](const ir_declaration& declaration, bool declared = false) {
        const auto ends_operand = [](const token& value) {
            return value.kind == token_kind::identifier || value.text == ")" ||
                value.text == "]" || value.text == ">" ||
                value.kind == token_kind::integer_literal ||
                value.kind == token_kind::string_literal ||
                value.kind == token_kind::character_literal;
        };
        auto result = std::set<std::string>{};
        const auto& span = declaration.span;
        const auto first = std::lower_bound(source_tokens.begin(), source_tokens.end(),
            at(span.begin),
            [&](const auto* value, const auto& position) { return at(value->span.begin) < position; });
        auto depth = 0;
        for (auto current = first;
             current != source_tokens.end() && at((*current)->span.begin) <= source_end(declaration);
             ++current) {
            const auto& value = **current;
            if (value.text == "(" || value.text == "[" || value.text == "{") ++depth;
            else if (value.text == ")" || value.text == "]" || value.text == "}") --depth;
            // `k :== v` declares with `:=` and `=`.
            if (declared && depth == 0 && (value.text == "==" || value.text == ":=")) {
                declared = false;
                continue;
            }
            if (value.kind == token_kind::keyword && value.text == "for") {
                result.insert({"begin", "end", "operator*", "operator++", "operator!=",
                               "operator=="});
            }
            // A written name, as in `a.operator+(b)` or `N::operator+(a, b)`,
            // that does not declare a function.
            else if (value.kind == token_kind::identifier &&
                     (current + 1 == source_tokens.end() || (*(current + 1))->text != ":")) {
                auto name = std::string_view{value.text};
                if (const auto last = name.rfind("::"); last != std::string_view::npos) {
                    name.remove_prefix(last + 2);
                }
                if (name.starts_with("operator") && name.size() > 8 && name[8] != '_' &&
                    std::isalnum(static_cast<unsigned char>(name[8])) == 0) {
                    result.emplace(name);
                }
            }
            else if (value.text == "(") {
                if (current != first && ends_operand(**(current - 1))) result.insert("operator()");
            }
            else if (value.text == "[") result.insert("operator[]");
            else if (value.kind == token_kind::punctuation ||
                     value.kind == token_kind::pointer_dereference ||
                     value.kind == token_kind::pointer_suffix) {
                result.insert("operator" + value.text);
                if (value.text == "!=") result.insert("operator==");
                if (value.text == "<" || value.text == ">" || value.text == "<=" ||
                    value.text == ">=") {
                    result.insert("operator<=>");
                }
            }
        }
        return result;
    };
    // The type of this translation unit of the object that the tokens before
    // the `.` at `dot` name: `x`, `this`, or a data member `x.m` of such a
    // type, with the object or parameter `x` declared with that type; or null.
    const auto type_before = [&](const auto& self, const token* dot) -> const scope_model::entry* {
        if (dot == tokens.data()) return nullptr;
        const auto* object = dot - 1;
        const auto after_dot = object != tokens.data() && (object - 1)->text == ".";
        if (object->text == "this" && !after_dot) {
            return scopes.enclosing_type(scopes.at(object->span.begin));
        }
        if (object->kind != token_kind::identifier ||
            (object != tokens.data() && (object - 1)->text == "..")) {
            return nullptr;
        }
        const auto* owner = after_dot ? self(self, object - 1) : nullptr;
        if (after_dot && owner == nullptr) return nullptr;
        const auto* found = owner != nullptr ? scopes.member(*owner, object->text)
                                             : scopes.lookup(object->text, scopes.at(object->span.begin));
        if (found == nullptr || (found->kind != scope_model::entry_kind::object &&
                                 found->kind != scope_model::entry_kind::parameter)) {
            return nullptr;
        }
        const auto* type = &found->type;
        while (type->kind == type_kind::constant && !type->children.empty()) {
            type = &type->children.front();
        }
        if (type->kind != type_kind::name || type->components.empty()) return nullptr;
        auto name = std::string{type->is_global ? "::" : ""};
        for (const auto& component : type->components) {
            if (&component != &type->components.front()) name += "::";
            name += component.identifier;
        }
        const auto* named = scopes.lookup(name, {found->scope, found->ordinal});
        if (named != nullptr) named = scopes.resolve(*named);
        return named != nullptr && named->kind == scope_model::entry_kind::type ? named : nullptr;
    };
    // Whether `value`, after `.`, names a member of the type `type_before` finds.
    const auto object_has_member = [&](const token* value) {
        if (value == tokens.data() || (value - 1)->text != ".") return false;
        const auto* type = type_before(type_before, value - 1);
        return type != nullptr && scopes.member(*type, value->text) != nullptr;
    };
    // Whether the text of `declaration`, other than by the parameters and
    // locals it names, names a Cpp2 type or concept, or anything not declared
    // ahead of all type definitions; without `own_name`, a member's, other
    // than by the name it declares or the last part of a name, not after `.`
    // but `this.` or an object of a type with that member, that lookup finds
    // to be a function or object outside a namespace, as another member.
    const auto names_any = [&](const ir_declaration& declaration, const auto& predicate,
                               bool own_name = true) {
        auto first = std::lower_bound(identifiers.begin(), identifiers.end(),
            at(declaration.span.begin),
            [&](const auto* value, const auto& position) { return at(value->span.begin) < position; });
        if (!own_name && first != identifiers.end() && (*first)->text == declaration.name) ++first;
        for (; first != identifiers.end() && at((*first)->span.begin) <= source_end(declaration);
             ++first) {
            if (local_identifiers.contains(*first)) continue;
            const auto& text = (*first)->text;
            // `this.f` names the member, as `x.f` does for `x` of a type with a member `f`.
            const auto after_dot = *first != tokens.data() &&
                ((*first - 1)->text == "." || (*first - 1)->text == "..") &&
                (*first - 1 == tokens.data() || (*first - 2)->text != "this");
            auto checked_end = text.size();
            if (!own_name && after_dot && object_has_member(*first)) checked_end = 0;
            if (!own_name && !after_dot) {
                const auto* found = scopes.lookup(text, scopes.at((*first)->span.begin));
                if (found != nullptr && scopes.enclosing_namespace(found->scope) != found->scope &&
                    (found->kind == scope_model::entry_kind::function ||
                     found->kind == scope_model::entry_kind::object)) {
                    const auto last = text.rfind("::");
                    checked_end = last == std::string::npos ? 0 : last;
                }
            }
            // Each part of a qualified name `N::x`.
            for (std::size_t begin = 0; begin < checked_end;) {
                const auto end = std::min(text.find("::", begin), checked_end);
                if (predicate(text.substr(begin, end - begin))) return true;
                begin = end + 2;
            }
        }
        return false;
    };
    // A function whose result type is deduced and that is not constexpr is
    // defined with the other functions, which is late for a call. Types named
    // in `complete` are not late.
    auto deduced_runtime_names = std::set<std::string>{};
    ir_detail::visit_declarations(program.declarations, [&](const ir_declaration& declaration) {
        if (declaration.kind == declaration_kind::function && !declaration.is_constexpr &&
            deduces_result_type(declaration)) {
            deduced_runtime_names.insert(declaration.name);
        }
    });
    // Each type name with the end of its last declaration, and the types that
    // need each name complete: that hold it whole, derive from it, name it in
    // their template heads or qualify a name with it in a data member's
    // initializer or a constant's value (`T` in `v: int = T::k();`).
    auto type_ends = std::map<std::string, std::pair<std::uint32_t, std::uint32_t>>{};
    auto held_by = std::multimap<std::string, std::string>{};
    ir_detail::visit_declarations(program.declarations, [&](const ir_declaration& declaration) {
        if (declaration.kind != declaration_kind::type &&
            declaration.kind != declaration_kind::concept_declaration) {
            return;
        }
        auto& end = type_ends[declaration.name];
        end = std::max(end, at(declaration.span.end));
        auto held = complete_type_names(declaration);
        held.merge(template_head_names(declaration));
        held.merge(default_complete_names(declaration));
        held.merge(initializer_qualifiers(declaration));
        for (auto& name : held) held_by.emplace(std::move(name), declaration.name);
    });
    // The names of the types that need `type` or one of its nested types
    // complete, directly or through others.
    auto holders = std::map<const ir_declaration*, std::set<std::string>>{};
    const auto holders_of = [&](const ir_declaration& type) -> const std::set<std::string>& {
        const auto [found, added] = holders.try_emplace(&type);
        if (!added) return found->second;
        auto pending = std::vector<std::string>{};
        const auto add = [&](const auto& self, const ir_declaration& nested) -> void {
            pending.push_back(nested.name);
            for (const auto& member : nested.members) {
                if (is_type(member)) self(self, member);
            }
        };
        add(add, type);
        while (!pending.empty()) {
            const auto name = std::move(pending.back());
            pending.pop_back();
            for (auto [entry, last] = held_by.equal_range(name); entry != last; ++entry) {
                if (found->second.insert(entry->second).second) pending.push_back(entry->second);
            }
        }
        return found->second;
    };
    // The namespace-scope `==` constants and functions by name, and the other
    // names that are not hoisted.
    auto in_namespace = std::multimap<std::string, const ir_declaration*, std::less<>>{};
    auto unhoisted_others = cpp1_declared_names(source);
    ir_detail::visit_declarations(program.declarations, [&](const ir_declaration& declaration) {
        const auto at_namespace_scope = declaration.scope == declaration_scope::file ||
            declaration.scope == declaration_scope::namespace_scope;
        if (at_namespace_scope && (declaration.kind == declaration_kind::function ||
                                   (declaration.kind == declaration_kind::object &&
                                    !declaration.alias.empty()))) {
            in_namespace.emplace(declaration.name, &declaration);
        }
        else if (unhoisted_names.contains(declaration.name)) {
            unhoisted_others.insert(declaration.name);
        }
    });
    // The conditional branches and `#pragma` push regions of the source, and
    // the `#pragma` lines that enter or leave none of them.
    const auto regions = find_directive_regions(source);
    // The pragma lines that enter or leave no region, and the lines that
    // may define or undefine a macro, with its name, empty for an `#include`.
    auto pragmas = std::vector<std::uint32_t>{};
    auto macro_lines = std::map<std::uint32_t, std::string>{};
    {
        auto region_lines = std::set<std::uint32_t>{};
        for (const auto& region : regions.regions) {
            region_lines.insert(region.line);
            region_lines.insert(region.closing);
        }
        for (std::size_t index = 0; index < source.lines().size(); ++index) {
            const auto number = static_cast<std::uint32_t>(index + 1);
            const auto name = directive_name(source, index);
            if (name == "pragma" && !region_lines.contains(number)) pragmas.push_back(number);
            if (name == "define" || name == "undef" || name.starts_with("include")) {
                auto& macro = macro_lines[number];
                if (!name.starts_with("include")) {
                    detail::for_each_word(directive_text(source, index), [&](std::string_view word) {
                        if (macro.empty() && word != "define" && word != "undef") macro = word;
                    });
                }
            }
        }
        // A Cpp1 line that applies a pragma by the `_Pragma` operator, also
        // through a macro, is such a `#pragma` line too.
        for (const auto* word : {"_Pragma", "__pragma"}) {
            const auto found = cpp1_words.find(word);
            if (found == cpp1_words.end()) continue;
            for (const auto line : found->second) {
                if (source.lines()[line - 1].category == source_category::cpp1) pragmas.push_back(line);
            }
        }
        std::ranges::sort(pragmas);
    }
    const auto chain_of = [&](std::uint32_t line) -> const std::vector<std::size_t>& {
        return regions.chains[regions.line_chains[line - 1]];
    };
    // Whether line `line` is compiled only when line `to` is not: it is in
    // another branch of an `#if` group that holds `to`.
    const auto excludes = [&](std::uint32_t line, std::uint32_t to) {
        const auto& left = chain_of(line);
        const auto& right = chain_of(to);
        const auto [first, second] = std::ranges::mismatch(left, right);
        if (first == left.end() || second == right.end()) return false;
        const auto& branch = regions.regions[*second];
        return branch.closing != 0 && branch.closing == regions.regions[*first].closing &&
            directive_name(source, branch.line - 1) != "pragma";
    };
    // Whether a declaration at line `to` may not move to line `from`, before
    // it: when a `#pragma` between them that `to` may be compiled with, such
    // as `pack`, could change how it is compiled, or when a `#define`,
    // `#undef` or `#include` could change the condition of a region that a
    // copy of its directives enters at `from`: one that holds `from` and not
    // `to`, from its opening to `from`, or one that holds `to` and not
    // `from`, from `from` to its opening, where the line it holds may be
    // compiled with it. A declaration moved out of regions is emitted in copies of their
    // directives, and the regions it is moved out of are left before it and
    // entered again after it by copies of theirs.
    const auto crosses_directive = [&](std::uint32_t from, std::uint32_t to) {
        if (std::any_of(std::ranges::lower_bound(pragmas, from), pragmas.end(),
                        [&](auto line) { return line < to && !excludes(line, to); })) {
            return true;
        }
        // Whether a line from `first` to before `last` that line `at` may be
        // compiled with may change the conditions of the regions `chain` holds
        // from index `shared` on: an `#include`, or a `#define` or `#undef` of
        // a word of the directives that enter them other than `defined`, or of
        // a macro they name.
        const auto changes = [&](const std::vector<std::size_t>& chain, std::size_t shared,
                                 std::uint32_t first, std::uint32_t last, std::uint32_t at) {
            auto words = std::set<std::string>{};
            for (auto index = shared; index < chain.size(); ++index) {
                for (const auto opening : regions.opening(chain[index])) {
                    const auto name = directive_name(source, opening - 1);
                    auto text = directive_text(source, opening - 1);
                    text.remove_prefix(text.find(name) + name.size());
                    for (auto line = std::size_t{opening};; ++line) {
                        detail::for_each_word(text, [&](std::string_view word) { words.emplace(word); });
                        if (!continues_line(source, line)) break;
                        text = source.lines()[line].text;
                    }
                }
            }
            add_macro_words(words);
            words.erase("defined");
            for (auto entry = macro_lines.lower_bound(first);
                 !words.empty() && entry != macro_lines.end() && entry->first < last; ++entry) {
                if ((entry->second.empty() || words.contains(entry->second)) &&
                    !excludes(entry->first, at)) {
                    return true;
                }
            }
            return false;
        };
        const auto& outer = chain_of(from);
        const auto& inner = chain_of(to);
        const auto shared = static_cast<std::size_t>(
            std::ranges::mismatch(outer, inner).in1 - outer.begin());
        return (shared < inner.size() &&
                changes(inner, shared, from, regions.opening(inner.back()).back(), to)) ||
            (shared < outer.size() &&
             changes(outer, shared, regions.opening(outer[shared]).front(), from, from));
    };
    // Whether a Cpp1 line or directive from line `from` to before `to` that
    // `to` may be compiled with may declare or include what `declaration`
    // names other than its parameters: a word of such a line other than `std`
    // and Cpp1 keywords, or, after an `#include` or import there, any name not
    // declared in Cpp2. A move `crosses_directive` blocks counts too.
    const auto cpp1_between = [&](std::uint32_t from, std::uint32_t to,
                                  const ir_declaration& declaration) {
        if (crosses_directive(from, to)) return true;
        const auto within = [&](std::uint32_t line) {
            return line >= from && line < to && !excludes(line, to);
        };
        const auto included = std::ranges::any_of(include_lines, within);
        auto own = std::set<std::string>{};
        for (const auto& parameter : declaration.template_parameters) own.insert(parameter.name);
        for (const auto& parameter : declaration.parameters) own.insert(parameter.name);
        for (const auto& named : declaration.named_returns) own.insert(named.value.name);
        return names_any(declaration, [&](const std::string& part) {
            if (cpp2_names.contains(part) || own.contains(part) || is_cpp1_reserved_name(part) ||
                is_fundamental_type_keyword(part)) {
                return false;
            }
            if (included) return true;
            const auto word = cpp1_words.find(part);
            return part != "std" && word != cpp1_words.end() &&
                std::ranges::any_of(word->second, within);
        });
    };
    // Whether `declaration` names, other than by its parameters, its locals
    // and members after `.`, a word that first appears in a Cpp1 line or
    // directive after it, which that line may declare, or a name not declared
    // in Cpp2 before an `#include` or import, or may call an operator function
    // that such a line may declare.
    const auto names_later_cpp1 = [&](const ir_declaration& declaration) {
        if (!cpp1_operator_lines.empty() &&
            std::ranges::any_of(called_operators(declaration, true), [&](const std::string& name) {
                const auto found = cpp1_operator_lines.find(name);
                return found != cpp1_operator_lines.end() &&
                    found->second > declaration.span.begin.line;
            })) {
            return true;
        }
        auto own = std::set<std::string>{};
        for (const auto& parameter : declaration.template_parameters) own.insert(parameter.name);
        for (const auto& parameter : declaration.parameters) own.insert(parameter.name);
        for (const auto& named : declaration.named_returns) own.insert(named.value.name);
        const auto first = std::lower_bound(source_tokens.begin(), source_tokens.end(),
            at(declaration.span.begin),
            [&](const auto* value, const auto& position) { return at(value->span.begin) < position; });
        auto last = first;
        while (last != source_tokens.end() && at((*last)->span.begin) <= source_end(declaration)) {
            if ((*last)->kind == token_kind::identifier && last + 1 != source_tokens.end() &&
                ((*(last + 1))->text == ":" || (*(last + 1))->text == ":=")) {
                own.insert((*last)->text);
            }
            ++last;
        }
        // A literal `5_km` calls `operator""_km`.
        const auto calls_later_literal = [&](const token& value) {
            if (value.kind != token_kind::integer_literal &&
                value.kind != token_kind::string_literal &&
                value.kind != token_kind::character_literal) {
                return false;
            }
            constexpr auto prefix = std::string_view{"operator\"\""};
            for (auto entry = cpp1_operator_lines.lower_bound(prefix);
                 entry != cpp1_operator_lines.end() && entry->first.starts_with(prefix); ++entry) {
                if (entry->second > declaration.span.begin.line &&
                    value.text.ends_with(entry->first.substr(prefix.size()))) {
                    return true;
                }
            }
            return false;
        };
        // A later `#include` or import may declare any name not declared in
        // Cpp2, other than the words of Cpp2 and a metafunction's name.
        static const auto cpp2_words = std::set<std::string_view>{
            "in", "in_ref", "copy", "inout", "out", "move", "forward", "forward_ref",
            "implicit", "virtual", "override", "final", "that", "type", "pre", "post",
            "assert", "is", "as", "inspect", "next", "unique", "shared", "_"};
        const auto includes_after =
            !include_lines.empty() && include_lines.back() > declaration.span.begin.line;
        for (auto current = first; current != last; ++current) {
            const auto& value = **current;
            if (calls_later_literal(value)) return true;
            if (value.kind != token_kind::identifier || own.contains(value.text) ||
                (current != first &&
                 ((*(current - 1))->text == "." || (*(current - 1))->text == ".."))) {
                continue;
            }
            const auto part = value.text.substr(0, value.text.find("::"));
            if (cpp2_names.contains(part) || is_cpp1_reserved_name(part) ||
                is_fundamental_type_keyword(part)) {
                continue;
            }
            if (part == "std") continue;
            if (includes_after && !cpp2_words.contains(part) &&
                (current == first || (*(current - 1))->text != "@")) {
                return true;
            }
            const auto word = cpp1_words.find(part);
            if (word != cpp1_words.end() && word->second.front() > declaration.span.begin.line) {
                return true;
            }
        }
        return false;
    };
    // Whether the constant `value` names a later constant or constexpr function
    // that a Cpp1 line or directive between them keeps after it, or a
    // constexpr function that names a later Cpp1 line's word, which is
    // defined with the other functions. A generated constant, such as an
    // enumerator, names what its value names.
    auto later_cpp1_functions = std::map<const ir_declaration*, bool>{};
    const auto names_kept_after = [&](const ir_declaration& value) {
        const auto kept = [&](std::string_view part) {
            if (part == value.name) return false;
            const auto [first, last] = in_namespace.equal_range(part);
            return std::any_of(first, last, [&](const auto& entry) {
                const auto& other = *entry.second;
                if (other.kind == declaration_kind::function && other.is_constexpr) {
                    const auto [found, added] = later_cpp1_functions.try_emplace(&other, false);
                    if (added) found->second = names_later_cpp1(other);
                    if (found->second) return true;
                }
                return (other.kind == declaration_kind::object || other.is_constexpr) &&
                    other.span.begin.line > value.span.begin.line &&
                    cpp1_between(value.span.begin.line, other.span.begin.line, other);
            });
        };
        if (value.kind != declaration_kind::object) return false;
        if (!value.is_generated) return names_any(value, kept);
        auto names = std::set<std::string>{};
        add_identifiers(parse_expression_text(value.alias).tokens, names);
        return std::ranges::any_of(names, [&](std::string_view name) {
            for (std::size_t begin = 0; begin < name.size();) {
                const auto end = std::min(name.find("::", begin), name.size());
                if (kept(name.substr(begin, end - begin))) return true;
                begin = end + 2;
            }
            return false;
        });
    };
    // A constant, or a hoisted constexpr function, that names no Cpp2 type and
    // no function whose result type is deduced at run time, and only such
    // constants and functions, none of them kept after it, is defined where it
    // is declared, after what it names; with `before`, it is also declared
    // before `before`.
    auto in_order = std::map<const ir_declaration*, bool>{};
    const auto defined_before = [&](const auto& self, std::string_view name,
                                    std::optional<std::pair<std::uint32_t, std::uint32_t>> before)
        -> bool {
        const auto [first, last] = in_namespace.equal_range(name);
        if (first == last || unhoisted_others.contains(std::string{name})) return false;
        return std::all_of(first, last, [&](const auto& entry) {
            const auto* value = entry.second;
            if (before && source_end(*value) >= *before) return false;
            if (const auto found = in_order.find(value); found != in_order.end()) {
                return found->second;
            }
            // A function in a cycle is not.
            in_order.emplace(value, false);
            const auto result = (value->kind == declaration_kind::object ||
                                 (value->is_constexpr && is_hoisted_function(*value))) &&
                !names_any(*value, [&](const std::string& part) {
                    return part != value->name &&
                        (type_names.contains(part) || deduced_runtime_names.contains(part) ||
                         ((unhoisted_names.contains(part) || function_names.contains(part)) &&
                          !self(self, part, std::nullopt)));
                }) && !names_kept_after(*value);
            in_order[value] = result;
            return result;
        });
    };
    // The names by which `declaration` names only parameters and locals it
    // declares.
    const auto local_names = [&](const ir_declaration& declaration) {
        auto locals = std::set<std::string>{};
        auto others = std::set<std::string>{};
        for (auto first = std::lower_bound(identifiers.begin(), identifiers.end(),
                 at(declaration.span.begin),
                 [&](const auto* value, const auto& position) { return at(value->span.begin) < position; });
             first != identifiers.end() && at((*first)->span.begin) <= source_end(declaration);
             ++first) {
            (local_identifiers.contains(*first) ? locals : others).insert((*first)->text);
        }
        for (const auto& name : others) locals.erase(name);
        return locals;
    };
    // With `before`, the types each of whose declarations ends before it are
    // not late either, unless `before` is a type that they need complete, nor
    // are the constants defined before it, or, for a member of `before`,
    // before the first Cpp1 line or directive after it, which move ahead of it.
    // Nor is a name that only Cpp1 lines declare when every Cpp1 line or
    // directive holding it, and every `#include` or import, precedes the
    // declaration (or `before`), nor the name of an object already defined
    // before a Cpp1 line (`names_in_place`).
    auto names_in_place = std::set<std::string, std::less<>>{};
    const auto names_late = [&](const ir_declaration& declaration,
                                const std::set<std::string>& complete = {},
                                const ir_declaration* before = nullptr) {
        const auto line = (before == nullptr ? declaration : *before).span.begin.line;
        const auto cpp1_before = [&](const std::string& part) {
            const auto word = cpp1_words.find(part);
            return !cpp2_names.contains(part) && word != cpp1_words.end() &&
                word->second.back() < line &&
                (include_lines.empty() || include_lines.back() < line);
        };
        auto constants_end = before == nullptr ? std::pair{0u, 0u} : at(before->span.begin);
        if (before != nullptr && declaration.scope == declaration_scope::type_scope) {
            const auto next = std::ranges::upper_bound(cpp1_lines, source_end(*before).first);
            constants_end = next == cpp1_lines.end() ? std::pair{UINT32_MAX, UINT32_MAX}
                                                     : std::pair{*next, 0u};
        }
        const auto late_type = [&](const std::string& part) {
            const auto end = type_ends.find(part);
            return type_names.contains(part) && !complete.contains(part) &&
                (before == nullptr || end == type_ends.end() ||
                 end->second >= at(before->span.begin) ||
                 (is_type(*before) && holders_of(*before).contains(part)));
        };
        // A type alias names the types it holds whole. A member's own name, or
        // another member's, does not name a function of its namespace, nor
        // does an object's own name name anything.
        return names_any(declaration, [&](const std::string& part) {
            if (declaration.kind == declaration_kind::object && part == declaration.name) return false;
            return late_type(part) || std::ranges::any_of(alias_types(part), late_type) ||
                (unhoisted_names.contains(part) && !cpp1_before(part) &&
                 !names_in_place.contains(part) &&
                 (before == nullptr || !defined_before(defined_before, part, constants_end))) ||
                (part != declaration.name && deduced_runtime_names.contains(part));
        }, declaration.scope != declaration_scope::type_scope) ||
            names_later_cpp1(declaration);
    };
    // The last line of a declaration that names each name where Cpp1 checks it
    // as it is declared, among the types: in an object's type, a data member's
    // initializer or a type alias.
    auto declaration_name_lines = std::map<std::string, std::uint32_t, std::less<>>{};
    // And the first such line.
    auto declaration_first_name_lines = std::map<std::string, std::uint32_t, std::less<>>{};
    ir_detail::visit_declarations(program.declarations, [&](const ir_declaration& declaration) {
        auto names = std::set<std::string>{};
        if (declaration.kind == declaration_kind::object && declaration.alias.empty()) {
            add_type_names(declaration.type, names);
            if (declaration.scope == declaration_scope::type_scope) {
                add_identifiers(declaration.body.tree().tokens, names);
            }
        }
        else if (declaration.kind == declaration_kind::type && !declaration.alias.empty()) {
            add_type_names(parse_type(declaration.alias), names);
        }
        for (const auto& name : names) {
            auto& line = declaration_name_lines[name];
            line = std::max(line, declaration.span.begin.line);
            declaration_first_name_lines.try_emplace(name, declaration.span.begin.line);
        }
    });
    // A hoisted constexpr function that names nothing declared later, such as
    // a type declared after it, is defined where it appears, so Cpp1 code after
    // it, such as a `static_assert`, and constants can evaluate it, as is one
    // whose result type is deduced and that a later Cpp1 line, object type,
    // data member or type alias names, so that it can call it. The others are
    // defined with the other functions.
    auto is_defined_in_place = [&](const ir_declaration& declaration) {
        const auto named_after = [&] {
            const auto word = cpp1_words.find(declaration.name);
            const auto named = declaration_name_lines.find(declaration.name);
            return (word != cpp1_words.end() && word->second.back() > declaration.span.end.line) ||
                (named != declaration_name_lines.end() && named->second > declaration.span.end.line);
        };
        return (declaration.is_constexpr ||
                (deduced_runtime_names.contains(declaration.name) && named_after())) &&
            is_hoisted_function(declaration) && !names_late(declaration, {}, &declaration);
    };
    // Likewise a constexpr member function that names nothing declared later is
    // defined in its type. Its body sees the types in its outermost enclosing
    // type complete, but those defined after their enclosing type, and the
    // types declared before that type that do not need it complete, directly
    // or through others. A member whose result type is deduced cannot be
    // called in its outermost type before its definition, so one naming a
    // later such member, or one defined late, is defined late too.
    auto members_defined_late = std::set<const ir_declaration*>{};
    // A constexpr member function of a type that is not a template that names
    // an alias of its outermost type defined after that type, which GCC does
    // not let it read in the class, is defined after the alias, unless it is
    // defined late. One whose result type is deduced, which a later member
    // could not call, stays in the class. So is one whose result struct is
    // defined after that type defined after it.
    auto members_after_type = std::set<const ir_declaration*>{};
    // A member function whose result type is deduced and that a Cpp1 line,
    // object type, data member or type alias names is likewise defined in its
    // type, so that it can call it.
    auto deduced_members_in_class = std::set<const ir_declaration*>{};
    const auto in_type = [&](const ir_declaration& member) {
        return member.kind == declaration_kind::function &&
            member.scope == declaration_scope::type_scope &&
            (member.is_constexpr ||
             (deduces_result_type(member) && (cpp1_words.contains(member.name) ||
                                              declaration_name_lines.contains(member.name))));
    };
    const auto find_late_members = [&](const auto& self, const ir_declaration& declaration,
                                       const std::set<std::string>& complete,
                                       const std::set<std::string>& aliases_after,
                                       const ir_declaration& outermost, bool templated,
                                       std::vector<const ir_declaration*>& functions,
                                       const enclosing_type* outer) -> void {
        templated = templated || !declaration.template_parameters.empty();
        const auto enclosing = enclosing_type{&declaration, outer};
        for (const auto& member : declaration.members) {
            if (in_type(member)) {
                const auto in_template = templated || !member.template_parameters.empty();
                const auto reads_alias = !in_template &&
                    names_any(member, [&](const std::string& part) {
                        return aliases_after.contains(part);
                    });
                if (names_late(member, complete, &outermost)) members_defined_late.insert(&member);
                else if ((reads_alias && !deduces_result_type(member)) ||
                         (!in_template && is_named_return_struct_defined_after(member, &enclosing))) {
                    members_after_type.insert(&member);
                }
                functions.push_back(&member);
            }
            if (is_type(member)) {
                self(self, member, complete, aliases_after, outermost, templated, functions,
                     &enclosing);
            }
        }
    };
    const auto find_late_calls = [&](const std::vector<const ir_declaration*>& functions) {
        auto deduced_members = std::multimap<std::string, std::size_t>{};
        for (std::size_t index = 0; index < functions.size(); ++index) {
            if (deduces_result_type(*functions[index])) {
                deduced_members.emplace(functions[index]->name, index);
            }
        }
        // The functions that name each deduced one, and those late at first:
        // named late, or naming a later deduced one.
        auto users = std::vector<std::vector<std::size_t>>(functions.size());
        auto pending = std::vector<std::size_t>{};
        for (std::size_t index = 0; index < functions.size(); ++index) {
            const auto* member = functions[index];
            auto late = members_defined_late.contains(member);
            static_cast<void>(names_any(*member, [&](const std::string& part) {
                for (auto [entry, last] = deduced_members.equal_range(part); entry != last; ++entry) {
                    const auto* callee = functions[entry->second];
                    if (callee == member) continue;
                    users[entry->second].push_back(index);
                    if (at(callee->span.begin) > at(member->span.begin)) late = true;
                }
                return false;
            }));
            if (late) {
                members_defined_late.insert(member);
                pending.push_back(index);
            }
        }
        while (!pending.empty()) {
            const auto callee = pending.back();
            pending.pop_back();
            for (const auto user : users[callee]) {
                if (members_defined_late.insert(functions[user]).second) pending.push_back(user);
            }
        }
    };
    const auto find_types = [&](const auto& self, const ir_declaration& declaration) -> void {
        if (is_type(declaration)) {
            auto complete = std::set<std::string>{};
            const auto collect = [&](const auto& inner, const ir_declaration& type) -> void {
                complete.insert(type.name);
                const auto after = nested_types_defined_after(type);
                for (const auto& member : type.members) {
                    if (is_type(member) && std::ranges::find(after, &member) == after.end()) {
                        inner(inner, member);
                    }
                }
            };
            collect(collect, declaration);
            auto aliases_after = std::set<std::string>{};
            const auto collect_aliases = [&](const auto& inner, const ir_declaration& type) -> void {
                for (const auto& member : type.members) {
                    if (is_type(member)) inner(inner, member);
                    else if (!member.is_lazy && is_alias_defined_out_of_line(type, member)) {
                        aliases_after.insert(member.name);
                    }
                }
            };
            collect_aliases(collect_aliases, declaration);
            auto functions = std::vector<const ir_declaration*>{};
            find_late_members(find_late_members, declaration, complete, aliases_after, declaration,
                              false, functions, nullptr);
            find_late_calls(functions);
            return;
        }
        for (const auto& member : declaration.members) self(self, member);
    };
    for (const auto& declaration : program.declarations) find_types(find_types, declaration);
    ir_detail::visit_declarations(program.declarations, [&](const ir_declaration& member) {
        if (!in_type(member) || member.is_constexpr) return;
        if (members_defined_late.erase(&member) == 0) deduced_members_in_class.insert(&member);
    });
    expression_options.members_defined_late = &members_defined_late;
    expression_options.deduced_members_in_class = &deduced_members_in_class;
    // An object alias of its own type is defined right after its outermost
    // type, so that a constant after that type can evaluate it, when the
    // type's constexpr functions are defined in it and the alias names, or
    // uses the operator token of, no function but a member and nothing
    // declared later but the types in that outermost type.
    auto aliases_defined_early = std::set<const ir_declaration*>{};
    const auto find_early_aliases = [&](const auto& self, const ir_declaration& declaration)
        -> void {
        if (!is_type(declaration)) {
            for (const auto& member : declaration.members) self(self, member);
            return;
        }
        auto complete = std::set<std::string>{};
        auto aliases = std::vector<const ir_declaration*>{};
        // The functions defined after the aliases, which they cannot call.
        auto after_aliases = std::set<std::string>{};
        auto ready = true;
        const auto collect = [&](const auto& inner, const ir_declaration& type) -> void {
            complete.insert(type.name);
            for (const auto& member : type.members) {
                if (is_type(member)) inner(inner, member);
                else if (members_defined_late.contains(&member)) ready = false;
                else if (members_after_type.contains(&member)) after_aliases.insert(member.name);
                else if (!member.is_lazy && is_alias_defined_out_of_line(type, member)) {
                    aliases.push_back(&member);
                }
            }
        };
        collect(collect, declaration);
        if (!ready) return;
        for (const auto* alias : aliases) {
            if (!names_late(*alias, complete) &&
                !names_any(*alias, [&](const std::string& part) {
                    return function_names.contains(part);
                }, false) &&
                !names_any(*alias, [&](const std::string& part) {
                    return after_aliases.contains(part);
                }) &&
                std::ranges::none_of(called_operators(*alias, true), [&](const std::string& name) {
                    return function_names.contains(name);
                })) {
                aliases_defined_early.insert(alias);
            }
        }
    };
    for (const auto& declaration : program.declarations) {
        find_early_aliases(find_early_aliases, declaration);
    }
    // What each identifier of the source declares, or names where lookup
    // found it.
    auto referenced = std::map<std::pair<std::uint32_t, std::uint32_t>, symbol_id>{};
    for (const auto& value : input.symbols) referenced.emplace(at(value.span.begin), value.id);
    for (const auto& reference : input.references) {
        referenced.emplace(at(reference.span.begin), reference.symbol);
    }
    // A namespace-scope constant that names what is defined after the types (a
    // constexpr member defined late, a type-scope constant defined after all
    // types, a constexpr function that names one, such a constant, or an
    // object first declared at its definition) is
    // defined with the definitions, after what it names, and a constexpr
    // member that names one is defined late, as are its outermost type's
    // constants. A name that lookup found names what it found, and another
    // each declaration of that name; a constructor is named by its type's
    // name, and an operator function by its token.
    auto constants_defined_late = std::set<const ir_declaration*>{};
    auto declared_at_definition = std::set<const ir_declaration*>{};
    // The type of each `operator=` member, which names it as a constructor.
    auto constructed_types = std::map<const ir_declaration*, const ir_declaration*>{};
    // The namespace-scope aliases that name each name, `V: type == V_t;` for
    // `V_t`, which name that type too.
    auto aliases_of = std::multimap<std::string, const ir_declaration*, std::less<>>{};
    ir_detail::visit_declarations(program.declarations, [&](const ir_declaration& value) {
        if (value.kind != declaration_kind::type || value.alias.empty() ||
            value.scope == declaration_scope::type_scope) {
            return;
        }
        auto names = std::set<std::string>{};
        add_identifiers(parse_expression_text(value.alias).tokens, names);
        for (const auto& name : names) {
            if (name != value.name) aliases_of.emplace(name, &value);
        }
    });
    // `declaration` and the aliases that name it, through aliases.
    const auto named_with_aliases = [&](const ir_declaration& declaration) {
        auto named = std::vector<const ir_declaration*>{&declaration};
        for (std::size_t index = 0; index < named.size(); ++index) {
            for (auto [entry, last] = aliases_of.equal_range(named[index]->name); entry != last;
                 ++entry) {
                if (std::ranges::find(named, entry->second) == named.end()) {
                    named.push_back(entry->second);
                }
            }
        }
        return named;
    };
    {
        // The outermost type of each type-scope constant defined out of line,
        // and those constants of each outermost type.
        auto alias_types = std::map<const ir_declaration*, const ir_declaration*>{};
        auto type_aliases = std::multimap<const ir_declaration*, const ir_declaration*>{};
        auto outermost_types = std::map<const ir_declaration*, const ir_declaration*>{};
        const auto collect = [&](const auto& self, const ir_declaration& declaration,
                                 const ir_declaration* outermost) -> void {
            if (is_type(declaration) && outermost == nullptr) outermost = &declaration;
            for (const auto& member : declaration.members) {
                if (outermost != nullptr) outermost_types.emplace(&member, outermost);
                if (is_type(declaration) && member.kind == declaration_kind::function &&
                    member.name == "operator=") {
                    constructed_types.emplace(&member, &declaration);
                }
                if (is_type(declaration) && !member.is_lazy &&
                    is_alias_defined_out_of_line(declaration, member)) {
                    alias_types.emplace(&member, outermost);
                    type_aliases.emplace(outermost, &member);
                }
                self(self, member, outermost);
            }
        };
        for (const auto& declaration : program.declarations) collect(collect, declaration, nullptr);
        // The declarations that may become late, by the names and symbols they mention.
        auto by_name = std::multimap<std::string, const ir_declaration*, std::less<>>{};
        auto by_symbol = std::multimap<symbol_id, const ir_declaration*>{};
        auto late = std::set<const ir_declaration*>{};
        auto pending = std::vector<const ir_declaration*>{};
        const auto make_late = [&](const ir_declaration& declaration) {
            if (!late.insert(&declaration).second) return;
            pending.push_back(&declaration);
            if (declaration.kind == declaration_kind::function) {
                if (declaration.scope != declaration_scope::type_scope) return;
                members_defined_late.insert(&declaration);
                const auto found = outermost_types.find(&declaration);
                if (found == outermost_types.end()) return;
                for (auto [entry, last] = type_aliases.equal_range(found->second); entry != last;
                     ++entry) {
                    aliases_defined_early.erase(entry->second);
                    if (!late.contains(entry->second)) {
                        late.insert(entry->second);
                        pending.push_back(entry->second);
                    }
                }
            }
            else if (alias_types.contains(&declaration)) aliases_defined_early.erase(&declaration);
            else if (declaration.scope == declaration_scope::type_scope) {
                // A typed constant defined in its class that names a late
                // constant is defined out of line, with the late constants.
                aliases_scope.define_out_of_line(declaration);
                const auto* outermost = outermost_types.at(&declaration);
                alias_types.emplace(&declaration, outermost);
                type_aliases.emplace(outermost, &declaration);
            }
            else constants_defined_late.insert(&declaration);
        };
        const auto index = [&](const ir_declaration& declaration) {
            auto first = std::lower_bound(identifiers.begin(), identifiers.end(),
                at(declaration.span.begin),
                [&](const auto* value, const auto& position) { return at(value->span.begin) < position; });
            for (; first != identifiers.end() && at((*first)->span.begin) <= source_end(declaration);
                 ++first) {
                if (const auto found = referenced.find(at((*first)->span.begin));
                    found != referenced.end()) {
                    if (found->second != declaration.symbol) by_symbol.emplace(found->second, &declaration);
                    // `M::w::f` found only as a scope that holds `f`, as the
                    // alias `w` of a template specialization, names it by name.
                    const auto* named = find_symbol(input, found->second);
                    const auto& text = (*first)->text;
                    const auto last = text.rfind("::");
                    if (named == nullptr || last == std::string::npos ||
                        std::string_view{text}.substr(last + 2) == named->name) {
                        continue;
                    }
                }
                const auto& text = (*first)->text;
                for (std::size_t begin = 0; begin < text.size();) {
                    const auto end = std::min(text.find("::", begin), text.size());
                    const auto part = text.substr(begin, end - begin);
                    if (part != declaration.name) by_name.emplace(part, &declaration);
                    begin = end + 2;
                }
            }
            for (auto& name : called_operators(declaration, true)) {
                if (name != declaration.name) by_name.emplace(std::move(name), &declaration);
            }
        };
        // The constants that may become late.
        const auto is_indexed_constant = [](const ir_declaration& value) {
            return value.kind == declaration_kind::object && !value.alias.empty() &&
                (value.scope == declaration_scope::file ||
                 value.scope == declaration_scope::namespace_scope ||
                 (value.scope == declaration_scope::type_scope && !value.is_lazy &&
                  !value.type.is_wildcard() && value.template_parameters.empty()));
        };
        ir_detail::visit_declarations(program.declarations, [&](const ir_declaration& value) {
            if ((value.kind == declaration_kind::function && value.is_constexpr) ||
                alias_types.contains(&value) || is_indexed_constant(value)) {
                index(value);
            }
        });
        ir_detail::visit_declarations(program.declarations, [&](const ir_declaration& value) {
            if (members_defined_late.contains(&value) ||
                (alias_types.contains(&value) && !aliases_defined_early.contains(&value))) {
                late.insert(&value);
                pending.push_back(&value);
            }
            // A namespace-scope constant can name, or use the operator token
            // of, a function whose result type is deduced at run time only
            // where it is not evaluated, as in a function expression's body,
            // which still needs that type.
            else if (value.kind == declaration_kind::object && !value.alias.empty() &&
                     (value.scope == declaration_scope::file ||
                      value.scope == declaration_scope::namespace_scope) &&
                     (names_any(value, [&](const std::string& part) {
                          return part != value.name && deduced_runtime_names.contains(part);
                      }) ||
                      std::ranges::any_of(called_operators(value), [&](const std::string& name) {
                          return deduced_runtime_names.contains(name);
                      }))) {
                make_late(value);
            }
        });
        // The declaration that holds each one below file scope.
        auto holder = std::map<const ir_declaration*, const ir_declaration*>{};
        const auto hold = [&](const auto& self, const ir_declaration& declaration) -> void {
            for (const auto& member : declaration.members) {
                holder.emplace(&member, &declaration);
                self(self, member);
            }
        };
        for (const auto& declaration : program.declarations) hold(hold, declaration);
        const auto chain = [&](const ir_declaration* declaration) {
            auto result = std::vector<const ir_declaration*>{};
            for (; declaration != nullptr; declaration = holder.contains(declaration)
                     ? holder.at(declaration) : nullptr) {
                result.push_back(declaration);
            }
            std::ranges::reverse(result);
            return result;
        };
        // Whether a name in the source of `declaration` may name `other`: one
        // that lookup found names what it found, and another each declaration
        // of its name.
        const auto names_declaration = [&](const ir_declaration& declaration,
                                           const auto& predicate) {
            auto first = std::lower_bound(identifiers.begin(), identifiers.end(),
                at(declaration.span.begin), [&](const auto* token, const auto& position) {
                    return at(token->span.begin) < position;
                });
            for (; first != identifiers.end() && at((*first)->span.begin) <= source_end(declaration);
                 ++first) {
                const auto& text = (*first)->text;
                const auto separator = text.rfind("::");
                const auto name = separator == std::string::npos
                    ? std::string_view{text} : std::string_view{text}.substr(separator + 2);
                if (name == declaration.name) continue;
                const auto found = referenced.find(at((*first)->span.begin));
                if (predicate(name, found == referenced.end() ? invalid_symbol : found->second)) {
                    return true;
                }
            }
            return false;
        };
        const auto is_named = [](const ir_declaration& other, symbol_id symbol) {
            return symbol == invalid_symbol || symbol == other.symbol;
        };
        // Whether `constant`, a constant or constexpr function outside the
        // namespace `space`, names a constant of `space` or of a namespace in
        // it, or such a function when `constant` is a constant, itself or
        // through such constants and
        // functions: a function needs only the functions it names declared.
        auto reaches = std::map<std::pair<const ir_declaration*, const ir_declaration*>, bool>{};
        const auto reaches_space = [&](const auto& self, const ir_declaration& constant,
                                       const ir_declaration& space) -> bool {
            const auto [found, added] = reaches.try_emplace({&constant, &space}, false);
            if (!added) return found->second;
            const auto result = names_declaration(constant, [&](std::string_view name, symbol_id symbol) {
                const auto [first, last] = in_namespace.equal_range(name);
                return std::any_of(first, last, [&](const auto& entry) {
                    const auto& other = *entry.second;
                    if (!is_named(other, symbol)) return false;
                    if (std::ranges::count(chain(&other), &space) != 0) {
                        return other.kind == declaration_kind::object ||
                            constant.kind == declaration_kind::object;
                    }
                    return (other.kind == declaration_kind::object || other.is_constexpr) &&
                        self(self, other, space);
                });
            });
            reaches[{&constant, &space}] = result;
            return result;
        };
        // Whether the constant or constexpr function `value` names a constant
        // or constexpr function of a later declaration than a namespace that
        // holds it, other than a block of that namespace, that `reaches_space`
        // that namespace: neither can then be defined before the other's block.
        const auto names_back = [&](const ir_declaration& value) {
            const auto own = chain(&value);
            return names_declaration(value, [&](std::string_view name, symbol_id symbol) {
                const auto [first, last] = in_namespace.equal_range(name);
                return std::any_of(first, last, [&](const auto& entry) {
                    const auto& other = *entry.second;
                    if ((other.kind != declaration_kind::object && !other.is_constexpr) ||
                        !is_named(other, symbol)) {
                        return false;
                    }
                    const auto theirs = chain(&other);
                    const auto shared = static_cast<std::size_t>(
                        std::ranges::mismatch(own, theirs).in1 - own.begin());
                    if (shared + 1 >= own.size() || shared >= theirs.size()) return false;
                    const auto& space = *own[shared];
                    const auto& block = *theirs[shared];
                    return is_namespace(space) && block.name != space.name &&
                        at(block.span.begin) > at(space.span.begin) &&
                        reaches_space(reaches_space, other, space);
                });
            });
        };
        // Whether the type-scope constant `value` qualifies a name with a type
        // that needs its outermost type complete, as `U` in `d: int == U::c;`
        // where `U` names `T::b`: it is defined after the types, so that
        // neither type needs the other complete.
        const auto qualifies_holder = [&](const ir_declaration& value) {
            if (value.scope != declaration_scope::type_scope) return false;
            const auto found = outermost_types.find(&value);
            if (found == outermost_types.end()) return false;
            auto own = std::set<std::string>{};
            for (auto pending = std::vector<const ir_declaration*>{found->second}; !pending.empty();) {
                const auto* type = pending.back();
                pending.pop_back();
                own.insert(type->name);
                for (const auto& member : type->members) {
                    if (is_type(member)) pending.push_back(&member);
                }
            }
            const auto& holders = holders_of(*found->second);
            const auto& tokens = parse_expression_text(value.alias).tokens;
            for (std::size_t index = 0; index + 1 < tokens.size(); ++index) {
                if (tokens[index].kind == expression_token_kind::identifier &&
                    tokens[index + 1].text == "::" && holders.contains(tokens[index].text) &&
                    !own.contains(tokens[index].text)) {
                    return true;
                }
            }
            return false;
        };
        // A namespace function or object whose declaration names a later
        // constant or constexpr function that a Cpp1 line or directive between
        // them keeps after it is first declared where it is defined, and a
        // constant whose value names one, or that `names_back`, is defined
        // late, as is what names a constexpr function that `names_back`, and
        // a type-scope constant whose value names a word of a later Cpp1 line,
        // as a constexpr member function that does is.
        ir_detail::visit_declarations(program.declarations, [&](const ir_declaration& value) {
            auto names = std::set<std::string>{};
            if (value.kind == declaration_kind::function &&
                value.scope != declaration_scope::type_scope) {
                names = signature_names(value);
            }
            else if (is_deferred_object(value)) add_type_names(value.type, names);
            // Whether a mention of `constant`'s name in `value` may name it: one
            // that lookup found names what it found.
            const auto names_constant = [&](const ir_declaration& constant) {
                auto first = std::lower_bound(identifiers.begin(), identifiers.end(),
                    at(value.span.begin), [&](const auto* token, const auto& position) {
                        return at(token->span.begin) < position;
                    });
                for (; first != identifiers.end() && at((*first)->span.begin) <= source_end(value);
                     ++first) {
                    const auto& text = (*first)->text;
                    const auto separator = text.rfind("::");
                    if ((separator == std::string::npos ? text : text.substr(separator + 2)) !=
                        constant.name) {
                        continue;
                    }
                    const auto found = referenced.find(at((*first)->span.begin));
                    if (found == referenced.end() || found->second == constant.symbol) return true;
                }
                return false;
            };
            const auto keeps_after = [&](std::string_view name) {
                const auto separator = name.rfind("::");
                const auto [first, last] = in_namespace.equal_range(
                    separator == std::string_view::npos ? name : name.substr(separator + 2));
                return std::any_of(first, last, [&](const auto& entry) {
                    const auto& constant = *entry.second;
                    return (constant.kind == declaration_kind::object ||
                            (constant.kind == declaration_kind::function && constant.is_constexpr)) &&
                        constant.span.begin.line > value.span.begin.line &&
                        cpp1_between(value.span.begin.line, constant.span.begin.line, constant) &&
                        names_constant(constant);
                });
            };
            if (is_indexed_constant(value) &&
                (names_kept_after(value) || names_back(value) || names_later_cpp1(value) ||
                 qualifies_holder(value))) {
                make_late(value);
            }
            else if (std::ranges::any_of(names, keeps_after)) {
                declared_at_definition.insert(&value);
                pending.push_back(&value);
            }
            if (value.kind == declaration_kind::function && value.is_constexpr &&
                value.scope == declaration_scope::namespace_scope && names_back(value)) {
                make_late(value);
            }
        });
        // A namespace function or object whose declaration names a late
        // constant or a late constexpr member is first declared where it is
        // defined, which makes what names it late in turn.
        for (;;) {
            while (!pending.empty()) {
                const auto* declaration = pending.back();
                pending.pop_back();
                // A constructor is named by its type.
                if (const auto found = constructed_types.find(declaration);
                    found != constructed_types.end()) {
                    declaration = found->second;
                }
                for (const auto* value : named_with_aliases(*declaration)) {
                    for (auto [entry, last] = by_name.equal_range(value->name); entry != last;
                         ++entry) {
                        make_late(*entry->second);
                    }
                    if (value->symbol == invalid_symbol) continue;
                    for (auto [entry, last] = by_symbol.equal_range(value->symbol); entry != last;
                         ++entry) {
                        make_late(*entry->second);
                    }
                }
            }
            auto late_names = std::set<std::string, std::less<>>{};
            for (const auto* constant : constants_defined_late) late_names.insert(constant->name);
            for (const auto* member : members_defined_late) late_names.insert(member->name);
            for (const auto* declared : declared_at_definition) late_names.insert(declared->name);
            ir_detail::visit_declarations(program.declarations, [&](const ir_declaration& value) {
                if (declared_at_definition.contains(&value)) return;
                auto names = std::set<std::string>{};
                if (value.kind == declaration_kind::function &&
                    value.scope != declaration_scope::type_scope) {
                    names = signature_names(value);
                }
                else if (is_deferred_object(value)) add_type_names(value.type, names);
                if (std::ranges::any_of(names, [&](std::string_view name) {
                        const auto separator = name.rfind("::");
                        return late_names.contains(separator == std::string_view::npos
                                                       ? name : name.substr(separator + 2));
                    })) {
                    declared_at_definition.insert(&value);
                    pending.push_back(&value);
                }
            });
            if (pending.empty()) break;
        }
    }
    for (const auto* member : members_after_type) {
        if (!members_defined_late.contains(member)) aliases_defined_early.insert(member);
    }
    expression_options.aliases_defined_early = &aliases_defined_early;
    // The namespace members that `move_named_objects` declares or defines
    // before an earlier member that names them.
    auto moved_objects = std::set<const ir_declaration*>{};
    // Those of them that move with their definitions but moved declared only.
    auto declared_ahead = std::set<const ir_declaration*>{};
    // The functions declared ahead of their definitions in a cycle of calls.
    auto declared_in_cycle = std::set<const ir_declaration*>{};
    // Each of them moved before an earlier member, with that member.
    auto moved_before = std::map<const ir_declaration*, const ir_declaration*>{};
    // Those of them defined with the type declarations, before every member.
    auto early_objects = std::set<const ir_declaration*>{};
    // Whether the using-declaration `declaration` must still wait when the
    // declarations before `reached` (by default, itself) have been emitted:
    // a function it names begins at or after `reached` and has not moved
    // ahead, or moved inside `rendering`, a namespace whose text is not
    // emitted yet.
    const auto is_late_using = [&](const ir_declaration& declaration,
                                   std::optional<source_position> reached = std::nullopt,
                                   const ir_declaration* rendering = nullptr) {
        const auto position = reached.value_or(declaration.span.begin);
        const auto at = std::pair{position.line, position.column};
        const auto [first, last] = unhoisted_functions.equal_range(using_declared_name(declaration));
        return is_function_using(declaration) && std::any_of(first, last, [&](const auto& entry) {
            const auto& function = *entry.second;
            const auto begin = std::pair{function.span.begin.line, function.span.begin.column};
            return begin >= at &&
                (!moved_objects.contains(&function) ||
                 (rendering != nullptr &&
                  begin < std::pair{rendering->span.end.line, rendering->span.end.column}));
        });
    };
    // A constexpr function, or a namespace function whose result type is
    // deduced and that an earlier object type, data member or type alias
    // names, that is not defined in place moves with its definition, so that
    // a constant or signature can evaluate it, or a declaration call it.
    auto moves_defined = [&](const ir_declaration& declaration) {
        const auto named_before = [&] {
            const auto first = declaration_first_name_lines.find(declaration.name);
            return first != declaration_first_name_lines.end() &&
                first->second < declaration.span.begin.line;
        };
        return declaration.kind == declaration_kind::function &&
            (declaration.is_constexpr ||
             (declaration.scope != declaration_scope::type_scope &&
              deduces_result_type(declaration) && named_before())) &&
            !is_defined_in_place(declaration);
    };
    // The functions whose result type is deduced, each with whether it is
    // defined where it appears rather than after the types.
    auto deduced_functions = std::multimap<std::string, std::pair<const ir_declaration*, bool>>{};
    ir_detail::visit_declarations(program.declarations, [&](const ir_declaration& declaration) {
        if (declaration.kind != declaration_kind::function || !deduces_result_type(declaration)) {
            return;
        }
        deduced_functions.emplace(declaration.name, std::pair{&declaration,
            is_defined_in_place(declaration) ||
                (declaration.scope == declaration_scope::type_scope &&
                 (declaration.is_constexpr || deduced_members_in_class.contains(&declaration)) &&
                 !members_defined_late.contains(&declaration))});
    });
    // The namespace-scope objects defined before a Cpp1 line.
    auto objects_in_place = std::set<const ir_declaration*>{};
    auto is_phase2 = [&](const ir_declaration& declaration) {
        return (declaration.kind == declaration_kind::function &&
                !is_defined_in_place(declaration) &&
                !(moves_defined(declaration) && moved_objects.contains(&declaration) &&
                  !declared_ahead.contains(&declaration))) ||
            late_usings.contains(&declaration) ||
            (is_deferred_object(declaration) && !objects_in_place.contains(&declaration)) ||
            constants_defined_late.contains(&declaration);
    };
    // The type forward declarations and hoisted function declarations come
    // first, then (`defaults`) those types again with the template parameter
    // defaults that name a Cpp2 type, object or function, which may be
    // declared later, and the types whose template parameter types, constraints or `requires`
    // clause name one or a function, then the concepts, which may name those
    // types, then (`late`) the forward declarations of types that a concept
    // constrains, each in source order.
    enum class type_stage : std::uint8_t { early, defaults, late };
    const auto is_constrained_type = [&](const ir_declaration& declaration) {
        const auto names = signature_names(declaration);
        return std::any_of(names.begin(), names.end(),
            [&](const auto& name) { return concept_names.contains(name); });
    };
    const auto has_late_head = [&](const ir_declaration& declaration) {
        const auto names = template_head_names(declaration);
        return std::any_of(names.begin(), names.end(), [&](const auto& name) {
            return function_names.contains(name) || unhoisted_names.contains(name);
        });
    };
    // Adds to `late` each concept, given by its name and the names it uses, that
    // names a concept in `late`, transitively.
    const auto add_dependent_concepts = [](std::set<std::string>& late,
            const std::vector<std::pair<std::string, std::set<std::string>>>& uses) {
        auto users = std::map<std::string, std::vector<const std::string*>>{};
        for (const auto& [name, names] : uses) {
            for (const auto& used : names) users[used].push_back(&name);
        }
        auto pending = std::vector<std::string>(late.begin(), late.end());
        while (!pending.empty()) {
            const auto used = std::move(pending.back());
            pending.pop_back();
            if (const auto found = users.find(used); found != users.end()) {
                for (const auto* name : found->second) {
                    if (late.insert(*name).second) pending.push_back(*name);
                }
            }
        }
    };
    // A concept that names what a Cpp1 line may declare, a function declared in
    // place after a using-directive, a using-declaration's name, a type that a
    // concept constrains, which is declared after the concepts, or such a
    // concept, is defined in source order.
    auto late_concepts = std::set<std::string>{};
    {
        auto constrained_types = std::set<std::string>{};
        ir_detail::visit_declarations(program.declarations, [&](const ir_declaration& declaration) {
            if (is_type(declaration) && is_constrained_type(declaration)) {
                constrained_types.insert(declaration.name);
            }
        });
        auto others = std::vector<std::pair<std::string, std::set<std::string>>>{};
        ir_detail::visit_declarations(program.declarations, [&](const ir_declaration& declaration) {
            if (!is_concept(declaration)) return;
            auto names = signature_names(declaration, true);
            add_identifiers(declaration.body.tree().tokens, names, true);
            auto own = std::set<std::string>{};
            for (const auto& parameter : declaration.template_parameters) own.insert(parameter.name);
            // A member of a Cpp2 type, `Z::k`, or `sizeof(Z)` needs that type complete.
            auto qualifiers = default_complete_names(declaration);
            add_qualifiers(declaration.body.tree().tokens, qualifiers);
            add_size_operands(declaration.body.tree().tokens, qualifiers);
            if (names_cpp1(declaration.span.begin.line, names, own) ||
                std::ranges::any_of(names, [&](const auto& name) {
                    return unhoisted_functions.contains(name) || using_names.contains(name) ||
                        (constrained_types.contains(name) && !own.contains(name));
                }) ||
                std::ranges::any_of(qualifiers, [&](const auto& name) {
                    return type_names.contains(name) && !own.contains(name);
                })) {
                late_concepts.insert(declaration.name);
            }
            else {
                others.emplace_back(declaration.name, std::move(names));
            }
        });
        add_dependent_concepts(late_concepts, others);
    }
    // A type whose template head or `requires` clause names a Cpp2 type, which
    // it may need complete, or what a Cpp1 line or a using-declaration may
    // declare, or whose template parameter defaults name that or a function
    // declared in place, after a using-directive, is first declared with its
    // definition.
    // The types whose template heads, `requires` clauses or template parameter
    // defaults name a type alias or constant that is not defined early.
    auto heads_named_late = std::set<const ir_declaration*>{};
    const auto is_declared_at_definition = [&](const ir_declaration& declaration) {
        if (!is_type(declaration)) return false;
        if (heads_named_late.contains(&declaration)) return true;
        auto roots = template_head_names(declaration, true);
        for (const auto& parameter : declaration.template_parameters) {
            add_type_names(parameter.default_type, roots, true);
            add_identifiers(parameter.default_value.tree().tokens, roots, true);
        }
        auto own = std::set<std::string>{};
        for (const auto& parameter : declaration.template_parameters) own.insert(parameter.name);
        if (names_cpp1(declaration.span.begin.line, roots, own) ||
            std::ranges::any_of(roots, [&](const auto& name) {
                return late_concepts.contains(name) || unhoisted_functions.contains(name) ||
                    using_names.contains(name);
            })) {
            return true;
        }
        auto names = template_head_names(declaration);
        names.merge(default_complete_names(declaration));
        return !is_constrained_type(declaration) &&
            std::any_of(names.begin(), names.end(),
                        [&](const auto& name) { return type_names.contains(name); });
    };
    const auto has_late_defaults = [&](const ir_declaration& declaration) {
        auto names = std::set<std::string>{};
        for (const auto& parameter : declaration.template_parameters) {
            add_type_names(parameter.default_type, names);
            add_identifiers(parameter.default_value.tree().tokens, names);
        }
        return std::any_of(names.begin(), names.end(), [&](const auto& name) {
            return type_names.contains(name) || unhoisted_names.contains(name) ||
                function_names.contains(name);
        });
    };
    auto render_type_declarations = [&](const auto& self, const ir_declaration& declaration,
                                        type_stage stage) -> line_text {
        // A namespace that a using-directive names is declared, even if empty.
        const auto in_stage = [&](const ir_declaration& value) {
            if (is_namespace(value)) {
                return stage == type_stage::early && directive_namespaces.contains(value.name);
            }
            if (!is_type(value)) return stage == type_stage::early && is_hoisted_function(value);
            if (is_declared_at_definition(value)) return false;
            if (is_constrained_type(value)) return stage == type_stage::late;
            if (has_late_head(value)) return stage == type_stage::defaults;
            return stage == type_stage::early ||
                (stage == type_stage::defaults && has_late_defaults(value));
        };
        // Each declaration begins on its source line, and its parameters on theirs.
        const auto on_line = [&](line_text text) {
            auto result = line_text{};
            auto lines = std::uint32_t{0};
            for (const auto& piece : text.pieces()) {
                lines += static_cast<std::uint32_t>(std::ranges::count(piece.text, '\n'));
            }
            result.begin_line(declaration.span.begin.line, declaration.span.begin.line + lines);
            result.append(std::move(text));
            result += "\n";
            return result;
        };
        if (!is_namespace(declaration) && in_stage(declaration)) {
            if (is_type(declaration)) {
                const auto with_defaults = stage != type_stage::early ||
                    is_constrained_type(declaration) || !has_late_defaults(declaration);
                return on_line(render_template_prefix(declaration, &scopes, with_defaults) +
                               render_constraint(declaration, &scopes) + "struct " +
                               render_name(declaration.name) + ";");
            }
            return on_line(function_declaration(declaration));
        }
        if (!is_namespace(declaration) || !contains(contains, declaration, in_stage)) return {};
        auto result = line_text{namespace_head(declaration.name) + " {\n"};
        for (const auto& member : declaration.members) result.append(self(self, member, stage));
        result += "}\n";
        return result;
    };
    // A namespace-scope object or `==` constant that the Cpp1 text of an
    // earlier member of its namespace names is declared before that member,
    // with the later objects and constexpr functions it names, so that a
    // signature or member initializer may use it regardless of order.
    // It moves only when nothing its own declaration names is declared between
    // the two, nor, at file scope, by a Cpp1 line between them.
    struct named_object final {
        const ir_declaration* object = nullptr;
        // The namespaces between the member list and the object.
        std::vector<const ir_declaration*> path;
    };
    struct member_index final {
        std::multimap<std::string, named_object> objects;
        std::multimap<std::string, const ir_declaration*> declared;
        // The using-directives, `using N::_;`, with their namespaces.
        std::vector<named_object> directives;
        // For a reopened namespace, the block of each declaration.
        std::map<const ir_declaration*, const std::vector<ir_declaration>*> blocks;
        // The namespace that holds each declaration below the member list.
        std::map<const ir_declaration*, const ir_declaration*> spaces;
    };
    // The Cpp1 text of each declaration that may move, and the declarations of
    // its member list that the text names.
    struct rendered_object final {
        line_text text;
        std::vector<const named_object*> objects;
        // Each with whether it may move too.
        std::vector<std::pair<const ir_declaration*, bool>> declared;
    };
    auto rendered_objects =
        std::map<std::pair<const ir_declaration*, const member_index*>, rendered_object>{};
    auto member_indexes = std::map<const std::vector<ir_declaration>*, member_index>{};
    auto block_names = std::map<const std::vector<ir_declaration>*,
                                std::set<std::string, std::less<>>>{};
    // The member lists of the blocks of each reopened namespace, by its first
    // block's, which each block's maps to: a namespace is one scope.
    using member_list = std::vector<ir_declaration>;
    auto namespace_blocks = std::map<const member_list*, std::vector<const member_list*>>{};
    auto first_block = std::map<const member_list*, const member_list*>{};
    const auto group_blocks = [&](const auto& self, const std::vector<const member_list*>& lists)
        -> void {
        auto named = std::map<std::string, std::vector<const member_list*>>{};
        for (const auto* list : lists) {
            for (const auto& member : *list) {
                if (is_namespace(member)) named[member.name].push_back(&member.members);
            }
        }
        for (auto& [name, blocks] : named) {
            self(self, blocks);
            for (const auto* block : blocks) first_block.emplace(block, blocks.front());
            if (blocks.size() > 1) namespace_blocks.emplace(blocks.front(), std::move(blocks));
        }
    };
    group_blocks(group_blocks, {&program.declarations});
    auto complete_names_of = std::map<const ir_declaration*, std::set<std::string>>{};
    const auto complete_names = [&](const ir_declaration& value) -> const std::set<std::string>& {
        auto found = complete_names_of.find(&value);
        if (found == complete_names_of.end()) {
            found = complete_names_of.emplace(&value, complete_type_names(value)).first;
        }
        return found->second;
    };
    // The type aliases by name.
    auto type_aliases = std::multimap<std::string, const ir_declaration*, std::less<>>{};
    ir_detail::visit_declarations(input.declarations, [&](const ir_declaration& value) {
        if (value.kind == declaration_kind::type && !value.alias.empty()) {
            type_aliases.emplace(value.name, &value);
        }
    });
    const auto position = [](source_position value) { return std::pair{value.line, value.column}; };
    // The names in a function expression's source, which its placeholder in
    // rendered text stands for until it is substituted.
    // The source names a capture `x$` as its `_N` name, so its expression's
    // names are added.
    auto lambda_names = std::map<std::string, std::set<std::string>, std::less<>>{};
    for (const auto* lambda : lambda_declarations) {
        auto& names = lambda_names[lambda->name];
        const auto add = [&](const std::string& text) {
            for (std::size_t begin = 0; begin < text.size();) {
                const auto end = std::min(text.find("::", begin), text.size());
                names.emplace(text.substr(begin, end - begin));
                begin = end + 2;
            }
        };
        auto first = std::lower_bound(identifiers.begin(), identifiers.end(),
            at(lambda->span.begin),
            [&](const auto* value, const auto& position) { return at(value->span.begin) < position; });
        for (; first != identifiers.end() && at((*first)->span.begin) <= at(lambda->span.end);
             ++first) {
            add((*first)->text);
        }
        const auto* expression = find_function_expression(input.function_expressions, lambda->name);
        if (expression == nullptr) continue;
        for (const auto& capture : expression->captures) {
            for (const auto& value : capture.expression.tree().tokens) {
                if (value.kind == expression_token_kind::identifier) add(value.text);
            }
        }
    }
    struct function_expression_names_scope final {
        const std::map<std::string, std::set<std::string>, std::less<>>* previous =
            program_function_expression_names;
        ~function_expression_names_scope() { program_function_expression_names = previous; }
    };
    const auto function_expression_names = function_expression_names_scope{};
    program_function_expression_names = &lambda_names;
    const auto names_in = [&](const line_text& rendered) {
        auto names = std::set<std::string>{};
        for (const auto& piece : rendered.pieces()) {
            const auto& text = piece.text;
            // Whether the word at hand is qualified by `cpp2::`, a runtime name
            // such as `cpp2::impl::in`, which no declaration names.
            auto runtime = false;
            for (std::size_t at = 0; at < text.size();) {
                // A literal or comment names nothing.
                if (const auto lexeme = detail::lexeme_at(text, at);
                    lexeme.kind != detail::lexeme_kind::none) {
                    at = std::max(lexeme.end, at + 1);
                    continue;
                }
                const auto first = static_cast<unsigned char>(text[at]);
                if (!std::isalnum(first) && first != '_') {
                    ++at;
                    continue;
                }
                auto end = at;
                while (end < text.size() &&
                       (std::isalnum(static_cast<unsigned char>(text[end])) || text[end] == '_')) {
                    ++end;
                }
                const auto qualified = at >= 3 && text.compare(at - 2, 2, "::") == 0 &&
                    (detail::is_identifier_continue(text[at - 3]) || text[at - 3] == '>');
                const auto word = std::string_view{text}.substr(at, end - at);
                runtime = qualified ? runtime : word == "cpp2";
                if (!std::isdigit(first) && !(qualified && runtime)) {
                    const auto name = std::string_view{text}.substr(at, end - at);
                    if (const auto found = lambda_names.find(name); found != lambda_names.end()) {
                        names.insert(found->second.begin(), found->second.end());
                    }
                    else names.emplace(name);
                    // `cpp2_class` renders the name `class`.
                    if (constexpr auto escape = std::string_view{"cpp2_"};
                        name.starts_with(escape) && is_escapable_cpp1_name(name.substr(escape.size()))) {
                        names.emplace(name.substr(escape.size()));
                    }
                }
                at = end;
            }
        }
        // A macro names the words of its definition, and a type alias the
        // types it holds whole.
        add_macro_words(names);
        for (const auto& name : std::vector<std::string>(names.begin(), names.end())) {
            const auto& types = alias_types(name);
            names.insert(types.begin(), types.end());
        }
        return names;
    };
    // The names by which `rendered`, the Cpp1 text of `declaration`, an object
    // or a type, names only itself or its members: its own name, its
    // declarator, since an object that reads itself is an error, and for a
    // type its members' names, which hide an outer declaration in it, unless
    // one is qualified as another declaration's, `::k` or `n::k`, not a type's
    // member's, `t::k` or `v<int>::k`.
    const auto own_names = [&](const ir_declaration& declaration, const line_text& rendered) {
        auto names = std::set<std::string>{declaration.name};
        if (is_type(declaration)) {
            for (const auto& member : declaration.members) names.insert(member.name);
        }
        for (const auto& piece : rendered.pieces()) {
            const auto& text = piece.text;
            for (auto at = text.find("::"); at != std::string::npos; at = text.find("::", at + 2)) {
                auto end = at + 2;
                while (end < text.size() && detail::is_identifier_continue(text[end])) ++end;
                auto begin = at;
                while (begin > 0 && detail::is_identifier_continue(text[begin - 1])) --begin;
                if ((at == 0 || text[at - 1] != '>') &&
                    !type_names.contains(text.substr(begin, at - begin))) {
                    names.erase(text.substr(at + 2, end - at - 2));
                }
            }
        }
        return names;
    };
    // Whether `rendered` names a member of `name`, as `name::m` or
    // `name<int>::m`, which needs that type complete.
    const auto names_member_of = [](const line_text& rendered, std::string_view name) {
        for (const auto& piece : rendered.pieces()) {
            const auto& text = piece.text;
            for (auto at = text.find(name); at != std::string::npos; at = text.find(name, at + 1)) {
                if (at > 0 && detail::is_identifier_continue(text[at - 1])) continue;
                auto end = at + name.size();
                if (end < text.size() && text[end] == '<') {
                    for (auto depth = 0; end < text.size(); ++end) {
                        if (text[end] == '<') ++depth;
                        else if (text[end] == '>' && --depth == 0) break;
                    }
                    ++end;
                }
                if (end < text.size() && text.compare(end, 2, "::") == 0) return true;
            }
        }
        return false;
    };
    // The names of namespaces that name nothing else and nominate no other
    // namespace, which qualify a name only as a member of a namespace of that
    // name.
    auto namespace_only_names = std::set<std::string, std::less<>>{};
    {
        auto other_names = std::set<std::string, std::less<>>{};
        ir_detail::visit_declarations(input.declarations, [&](const ir_declaration& value) {
            (is_namespace(value) ? namespace_only_names : other_names).insert(value.name);
            if (!is_namespace(value)) return;
            for (const auto& member : value.members) {
                if ((member.kind == declaration_kind::using_declaration &&
                     using_declared_name(member) == "_") ||
                    (is_namespace(member) && member.name == "_")) {
                    other_names.insert(value.name);
                }
            }
        });
        for (const auto& name : other_names) namespace_only_names.erase(name);
        for (const auto& name : cpp1_declared_names(source)) namespace_only_names.erase(name);
    }
    // The names of Cpp2 types that name no namespace, which qualify only the
    // names of their members.
    auto type_only_names = std::set<std::string, std::less<>>{};
    {
        auto other_names = cpp1_declared_names(source);
        ir_detail::visit_declarations(input.declarations, [&](const ir_declaration& value) {
            if (value.kind == declaration_kind::type) type_only_names.insert(value.name);
            else if (is_namespace(value)) other_names.insert(value.name);
        });
        for (const auto& name : other_names) type_only_names.erase(name);
    }
    // Whether `rendered`, the text of a declaration of the namespace `from`
    // below the member list, if any, may name `name` as declared in `space`,
    // likewise: unless each mention of it is qualified by the name of another
    // namespace or of a type, or is unqualified and `from` is another namespace
    // that declares that name in one of its blocks.
    const auto may_name_in = [&](const line_text& rendered, std::string_view name,
                                 const ir_declaration* space, const ir_declaration* from) {
        const auto first_of = [&](const ir_declaration* block) {
            const auto found = first_block.find(&block->members);
            return found == first_block.end() ? &block->members : found->second;
        };
        auto hidden = false;
        if (from != nullptr && (space == nullptr || first_of(from) != first_of(space))) {
            const auto blocks = namespace_blocks.find(first_of(from));
            const auto declares = [&](const member_list* list) {
                return std::ranges::any_of(*list, [&](const ir_declaration& member) {
                    return member.name == name;
                });
            };
            hidden = blocks == namespace_blocks.end() ? declares(&from->members)
                                                      : std::ranges::any_of(blocks->second, declares);
        }
        auto mentioned = false;
        for (const auto& piece : rendered.pieces()) {
            const auto& text = piece.text;
            for (auto at = text.find(name); at != std::string::npos; at = text.find(name, at + 1)) {
                const auto end = at + name.size();
                if ((at > 0 && detail::is_identifier_continue(text[at - 1])) ||
                    (end < text.size() && detail::is_identifier_continue(text[end]))) {
                    continue;
                }
                mentioned = true;
                if (at < 2 || text.compare(at - 2, 2, "::") != 0) {
                    if (!hidden) return true;
                    continue;
                }
                auto begin = at - 2;
                while (begin > 0 && detail::is_identifier_continue(text[begin - 1])) --begin;
                const auto qualifier = std::string_view{text}.substr(begin, at - 2 - begin);
                if ((!namespace_only_names.contains(qualifier) &&
                     !type_only_names.contains(qualifier)) ||
                    (space != nullptr && space->name == qualifier)) {
                    return true;
                }
            }
        }
        return !mentioned;
    };
    // The declarations of `members` and of the other blocks of its namespace.
    const auto index_of = [&](const std::vector<ir_declaration>& members) -> const member_index& {
        const auto first = first_block.find(&members);
        const auto* key = first != first_block.end() ? first->second : &members;
        const auto [found, added] = member_indexes.try_emplace(key);
        if (!added) return found->second;
        auto path = std::vector<const ir_declaration*>{};
        const std::vector<ir_declaration>* adding = nullptr;
        const auto add = [&](const auto& self, const std::vector<ir_declaration>& list) -> void {
            for (const auto& member : list) {
                found->second.declared.emplace(
                    member.kind == declaration_kind::using_declaration
                        ? using_declared_name(member) : member.name,
                    &member);
                if (!path.empty()) found->second.spaces.emplace(&member, path.back());
                if (is_namespace(member)) {
                    path.push_back(&member);
                    self(self, member.members);
                    path.pop_back();
                }
                else if (member.kind == declaration_kind::using_declaration &&
                         using_declared_name(member) == "_") {
                    found->second.directives.push_back(named_object{&member, path});
                }
                else if ((member.kind == declaration_kind::object && member.cpp1_text.empty() &&
                          !constants_defined_late.contains(&member) &&
                          !declared_at_definition.contains(&member)) ||
                         (member.kind == declaration_kind::function &&
                          !declared_at_definition.contains(&member) &&
                          (is_defined_in_place(member) || !is_hoisted_function(member) ||
                           moves_defined(member))) ||
                         member.kind == declaration_kind::type ||
                         member.kind == declaration_kind::namespace_node ||
                         (member.kind == declaration_kind::using_declaration &&
                          (!is_function_using(member) ||
                           !unhoisted_functions.contains(using_declared_name(member)))) ||
                         (is_concept(member) && late_concepts.contains(member.name))) {
                    found->second.objects.emplace(
                        member.kind == declaration_kind::using_declaration
                            ? using_declared_name(member) : member.name,
                        named_object{&member, path});
                    if (adding != nullptr) found->second.blocks.emplace(&member, adding);
                }
            }
        };
        if (const auto blocks = namespace_blocks.find(key); blocks != namespace_blocks.end()) {
            for (const auto* block : blocks->second) {
                adding = block;
                add(add, *block);
            }
        }
        else {
            add(add, members);
        }
        return found->second;
    };
    // Whether `value` calls `callee`, directly or through namespace-scope
    // functions.
    const auto calls = [&](const ir_declaration& value, const ir_declaration& callee) {
        auto seen = std::set<std::string>{value.name};
        auto pending = std::vector<const ir_declaration*>{&value};
        while (!pending.empty()) {
            const auto* caller = pending.back();
            pending.pop_back();
            if (names_any(*caller, [&](const std::string& part) {
                    if (part == callee.name) return true;
                    if (!seen.insert(part).second) return false;
                    for (auto [entry, last] = in_namespace.equal_range(part); entry != last;
                         ++entry) {
                        if (entry->second->kind == declaration_kind::function) {
                            pending.push_back(entry->second);
                        }
                    }
                    return false;
                })) {
                return true;
            }
        }
        return false;
    };
    // A function whose result type is deduced is defined before a hoisted
    // function that it calls and that calls it, which its body needs only
    // declared.
    const auto declared_enough = [&](const ir_declaration& caller,
                                     const ir_declaration& value) {
        return caller.kind == declaration_kind::function && deduces_result_type(caller) &&
            is_hoisted_function(caller) && value.kind == declaration_kind::function &&
            is_hoisted_function(value) && !deduces_result_type(value) &&
            !names_in(function_declaration(caller)).contains(value.name) &&
            calls(value, caller);
    };
    // Calls `emit` with each object that `rendered`, the text of `members[index]`,
    // names and that moves before it, and returns whether any did.
    // The operator functions that `declaration` may call where it is defined:
    // for a type, those its constants may call, at any depth, which Cpp1 may
    // evaluate in the type or right after it, but not those of a constant
    // defined after the types, and for a namespace, those of its members.
    const auto defined_operators = [&](const auto& self, const ir_declaration& declaration)
        -> std::set<std::string> {
        if (is_namespace(declaration)) {
            auto result = std::set<std::string>{};
            for (const auto& member : declaration.members) result.merge(self(self, member));
            return result;
        }
        if (!is_type(declaration)) return called_operators(declaration);
        auto result = std::set<std::string>{};
        for (const auto& member : declaration.members) {
            if (is_type(member)) result.merge(self(self, member));
            else if (member.kind == declaration_kind::object && !member.alias.empty() &&
                     (!is_alias_defined_out_of_line(declaration, member) ||
                      aliases_defined_early.contains(&member))) {
                result.merge(called_operators(member, true));
            }
        }
        return result;
    };
    // The namespace of each member list of a namespace.
    auto list_owners = std::map<const member_list*, const ir_declaration*>{};
    ir_detail::visit_declarations(program.declarations, [&](const ir_declaration& value) {
        if (is_namespace(value)) list_owners.emplace(&value.members, &value);
    });
    const auto move_named_objects = [&](const std::vector<ir_declaration>& members,
                                        std::size_t index, const line_text& rendered,
                                        bool file_scope, const auto& render,
                                        const auto& emit) -> bool {
        const auto& user = members[index];
        const auto level = ordering_level{user};
        const auto& entries = index_of(members);
        // A declaration of another block of the namespace moves into this one
        // only when it names a declaration of this block, which it follows;
        // otherwise it moves ahead with its own block.
        const auto elsewhere = [&](const ir_declaration& other) {
            const auto found = entries.blocks.find(&other);
            if (found == entries.blocks.end() || found->second == &members) return false;
            auto [names, added] = block_names.try_emplace(&members);
            if (added) {
                for (const auto& member : members) names->second.insert(member.name);
            }
            return !names_any(other, [&](std::string_view part) {
                return names->second.contains(part);
            });
        };
        auto visiting = std::set<const ir_declaration*>{};
        // `user` and the types being moved before it for it, and how many of
        // those that are types need each name complete.
        auto holders = std::multiset<const ir_declaration*>{};
        auto held_by_holders = std::map<std::string, std::size_t>{};
        const auto push_holder = [&](const ir_declaration& holder) {
            holders.insert(&holder);
            if (!is_type(holder)) return;
            for (const auto& name : complete_names(holder)) ++held_by_holders[name];
        };
        const auto pop_holder = [&](const ir_declaration& holder) {
            holders.erase(holders.find(&holder));
            if (!is_type(holder)) return;
            for (const auto& name : complete_names(holder)) {
                if (--held_by_holders[name] == 0) held_by_holders.erase(name);
            }
        };
        push_holder(user);
        auto moved = false;
        const auto after_user = [&](const ir_declaration& value) {
            return position(value.span.begin) > position(user.span.end);
        };
        // An earlier constexpr function that moves with its definition is
        // otherwise defined after every type, and what one defined early names
        // may be defined later.
        const auto not_yet_defined = [&](const ir_declaration& value) {
            return after_user(value) || moves_defined(value) || early_objects.contains(&value);
        };
        const auto moves_definition = [&](const ir_declaration& value) {
            return value.kind == declaration_kind::function &&
                (moves_defined(value) || is_defined_in_place(value));
        };
        // A function moving with its definition that calls one being tried
        // for it, in a cycle of calls, is defined after a declaration of that
        // one, unless the types that one names are not defined yet.
        auto trying = std::set<const ir_declaration*>{};
        const auto declares_cycle = [&](const ir_declaration& caller, const ir_declaration& function) {
            if (!trying.contains(&function) || !moves_definition(caller) ||
                !moves_defined(function) || !function.named_returns.empty() ||
                !caller.named_returns.empty()) {
                return false;
            }
            if (declared_in_cycle.contains(&function)) return true;
            const auto names = signature_names(function);
            if (std::ranges::any_of(names, [&](const std::string& name) {
                    const auto [first, last] = entries.objects.equal_range(name);
                    return std::any_of(first, last, [&](const auto& item) {
                        return is_type(*item.second.object) &&
                            not_yet_defined(*item.second.object) &&
                            !moved_objects.contains(item.second.object);
                    });
                })) {
                return false;
            }
            const auto [first, last] = entries.objects.equal_range(function.name);
            const auto callee = std::find_if(first, last, [&](const auto& item) {
                return item.second.object == &function;
            });
            if (callee == last) return false;
            const auto& path = callee->second.path;
            auto text = line_text{};
            for (const auto* space : path) text += namespace_head(space->name) + " { ";
            text += function_declaration(function);
            for (std::size_t level = 0; level < path.size(); ++level) text += " }";
            emit(function, std::move(text));
            declared_in_cycle.insert(&function);
            return true;
        };
        const auto try_move = [&](const auto& self, const named_object& entry) -> bool {
            const auto* object = entry.object;
            if (moved_objects.contains(object) && !early_objects.contains(object)) return true;
            if (!visiting.insert(object).second) return early_objects.contains(object);
            struct tried final {
                std::set<const ir_declaration*>& set;
                const ir_declaration* value;
                ~tried() { set.erase(value); }
            };
            trying.insert(object);
            const auto done_trying = tried{trying, object};
            const auto level = ordering_level{*object};
            const auto between = [&](const ir_declaration& value) {
                const auto at = position(value.span.begin);
                return position(user.span.begin) <= at && at < position(object->span.begin);
            };
            auto cached = rendered_objects.find({object, &entries});
            if (cached == rendered_objects.end()) {
                // An unhoisted function is first declared where it is defined.
                auto first = expression_options;
                first.first_declaration = !is_hoisted_function(*object);
                const auto ahead = moving_ahead_scope{user};
                auto value = rendered_object{moves_defined(*object)
                    ? render_declaration(*object, first) : render(*object), {}, {}};
                // Its own name does not name its overloads.
                auto names = names_in(value.text);
                const auto own_space = entries.spaces.find(object);
                const auto* from = own_space == entries.spaces.end() ? nullptr : own_space->second;
                names.merge(defined_operators(defined_operators, *object));
                const auto checks_own = object->kind == declaration_kind::object || is_type(*object);
                auto own = checks_own ? own_names(*object, value.text) : std::set<std::string>{};
                own.merge(local_names(*object));
                for (const auto& name : names) {
                    if (own.contains(name) || (!checks_own && name == object->name)) {
                        continue;
                    }
                    for (auto [other, last] = entries.objects.equal_range(name); other != last;
                         ++other) {
                        const auto& path = other->second.path;
                        if (other->second.object != object &&
                            may_name_in(value.text, name, path.empty() ? nullptr : path.back(), from)) {
                            value.objects.push_back(&other->second);
                        }
                    }
                    for (auto [other, last] = entries.declared.equal_range(name); other != last;
                         ++other) {
                        // A hoisted function is declared ahead of every type definition.
                        if (is_hoisted_function(*other->second) || other->second == object) continue;
                        const auto space = entries.spaces.find(other->second);
                        if (!may_name_in(value.text, name,
                                         space == entries.spaces.end() ? nullptr : space->second,
                                         from)) {
                            continue;
                        }
                        const auto [first, end] = entries.objects.equal_range(name);
                        value.declared.push_back({other->second, std::any_of(first, end,
                            [&](const auto& item) { return item.second.object == other->second; })});
                    }
                }
                cached = rendered_objects.emplace(std::pair{object, &entries}, std::move(value)).first;
            }
            const auto& rendering = cached->second;
            if (rendering.text.empty()) return false;
            // A type alias may name `user` or a type moved for it, or a type
            // that holds one of them whole, itself or through the types it
            // holds whole, or a type in `user` when it is a namespace, which
            // they cannot need complete, unless it names a member of that type
            // or holds an expression, as in `decltype(T().m)`; every type is
            // declared ahead but one first declared with its definition.
            const auto alias_names_holder = [&](const ir_declaration& other) {
                const auto& value = object->alias;
                if (value.find('(') != std::string::npos) return false;
                const auto qualifier = other.name + "::";
                for (auto found = value.find(qualifier); found != std::string::npos;
                     found = value.find(qualifier, found + 1)) {
                    if (found == 0 || !detail::is_identifier_continue(value[found - 1])) return false;
                }
                // `other` and the types it holds whole, itself or through those
                // it holds.
                auto holds = std::set<std::string>{};
                if (!is_declared_at_definition(other)) holds.insert(other.name);
                for (auto pending = std::vector<const ir_declaration*>{&other}; !pending.empty();) {
                    const auto* type = pending.back();
                    pending.pop_back();
                    for (const auto& name : complete_names(*type)) {
                        if (!holds.insert(name).second) continue;
                        const auto [first, last] = entries.objects.equal_range(name);
                        for (auto item = first; item != last; ++item) {
                            if (is_type(*item->second.object)) pending.push_back(item->second.object);
                        }
                    }
                }
                const auto held_part = [&](const auto& part, const ir_declaration& holder) -> bool {
                    if (holds.contains(holder.name)) return true;
                    if (!is_namespace(holder)) return false;
                    return std::ranges::any_of(holder.members, [&](const ir_declaration& member) {
                        return (is_type(member) || is_namespace(member)) && part(part, member);
                    });
                };
                return std::ranges::any_of(holders, [&](const ir_declaration* holder) {
                    return held_part(held_part, *holder);
                });
            };
            // What one defined early names may still need to move, but a type
            // alias does not move a type that `alias_names_holder` allows.
            if (early_objects.contains(object)) {
                for (const auto* other : rendering.objects) {
                    if (elsewhere(*other->object)) continue;
                    if (not_yet_defined(*other->object) &&
                        !(object->kind == declaration_kind::type && is_type(*other->object) &&
                          alias_names_holder(*other->object))) {
                        self(self, *other);
                    }
                }
                return true;
            }
            // A type may name a type that holds it whole, or one of `user` and
            // the types moved for it when one of them does, unless it holds
            // that type whole too, since every type is declared ahead but one
            // first declared with its definition.
            const auto& names = complete_names(*object);
            const auto holds_object = [&](const std::set<std::string>& holds) {
                return holds.contains(object->name) || std::ranges::any_of(entry.path,
                    [&](const auto* space) { return holds.contains(space->name); });
            };
            // Whether `holder` holds it whole, itself or through the types of
            // its member list that it holds whole.
            const auto held = [&](const ir_declaration* holder) {
                auto seen = std::set<const ir_declaration*>{holder};
                for (auto pending = std::vector<const ir_declaration*>{holder}; !pending.empty();) {
                    const auto* type = pending.back();
                    pending.pop_back();
                    if (!is_type(*type)) continue;
                    const auto& names = complete_names(*type);
                    if (holds_object(names)) return true;
                    for (const auto& name : names) {
                        const auto [first, last] = entries.objects.equal_range(name);
                        for (auto item = first; item != last; ++item) {
                            if (seen.insert(item->second.object).second) {
                                pending.push_back(item->second.object);
                            }
                        }
                    }
                }
                return false;
            };
            const auto chain_holds = held_by_holders.contains(object->name) ||
                std::ranges::any_of(entry.path, [&](const auto* space) {
                    return held_by_holders.contains(space->name);
                });
            // Whether the definition of `type` uses `name` where it needs that
            // type complete: anywhere but the signature, outside default
            // arguments and the types of parameters that have them, of a
            // member function that is defined after the types and has no named
            // return struct.
            const auto needs_complete = [&](const auto& inner, const ir_declaration& type,
                                            const std::string& name) -> bool {
                if (template_head_names(type, true).contains(name) ||
                    default_complete_names(type).contains(name)) {
                    return true;
                }
                return std::ranges::any_of(type.members, [&](const ir_declaration& member) {
                    if (member.kind == declaration_kind::function && member.named_returns.empty() &&
                        ((!member.is_constexpr && !deduced_members_in_class.contains(&member)) ||
                         members_defined_late.contains(&member))) {
                        auto defaults = std::set<std::string>{};
                        for (const auto& parameter : member.parameters) {
                            if (parameter.default_value.empty()) continue;
                            add_held_type_names(parameter.type, defaults);
                            add_identifiers(
                                parse_expression_text(parameter.default_value.source()).tokens,
                                defaults);
                        }
                        return std::ranges::any_of(defaults, [&](const std::string& text) {
                            return text == name || text.starts_with(name + "::");
                        });
                    }
                    if (is_type(member)) return inner(inner, member, name);
                    const auto needs = [&](std::string_view part) {
                        return part == name || alias_types(part).contains(name);
                    };
                    // A data member may point to it.
                    if (member.kind == declaration_kind::object && member.alias.empty()) {
                        auto used = std::set<std::string>{};
                        add_unpointed_names(member.type, used);
                        add_identifiers(member.body.tree().tokens, used);
                        return std::ranges::any_of(used, [&](std::string_view text) {
                            for (std::size_t begin = 0; begin < text.size();) {
                                const auto end = std::min(text.find("::", begin), text.size());
                                if (needs(text.substr(begin, end - begin))) return true;
                                begin = end + 2;
                            }
                            return false;
                        });
                    }
                    return names_any(member, needs);
                });
            };
            const auto names_holder = [&](const ir_declaration* other) {
                if (object->kind == declaration_kind::type && !object->alias.empty() &&
                    is_type(*other)) {
                    return alias_names_holder(*other);
                }
                return is_type(*object) && is_type(*other) && !names.contains(other->name) &&
                    !is_declared_at_definition(*other) && (held(other) ||
                     (chain_holds && holders.contains(other)) ||
                     !needs_complete(needs_complete, *object, other->name));
            };
            // A declaration between the two that it names and that is not moved
            // ahead. A namespace does not: what it names there is a member,
            // which is a declaration of its own. Nor does a concept defined
            // ahead of the types, or a function declared ahead in a cycle.
            // One moved before a member of `user` is emitted with `user`.
            const auto emitted_before_user = [&](const ir_declaration* value) {
                if (!moved_objects.contains(value)) return false;
                const auto found = moved_before.find(value);
                if (found == moved_before.end() || found->second == &user) return true;
                const auto at = position(found->second->span.begin);
                return at < position(user.span.begin) || position(user.span.end) <= at;
            };
            const auto blocks = [&](const auto& other) {
                if (names_holder(other.first) || is_namespace(*other.first) ||
                    elsewhere(*other.first)) {
                    return false;
                }
                if (is_concept(*other.first) && !late_concepts.contains(other.first->name)) {
                    return false;
                }
                return between(*other.first) && !emitted_before_user(other.first) &&
                    !declared_in_cycle.contains(other.first) &&
                    std::find(entry.path.begin(), entry.path.end(), other.first) == entry.path.end();
            };
            // One tried already, and not moved, stays.
            const auto movable = [&](const auto& other) {
                return other.second && other.first != &user && after_user(*other.first) &&
                    !visiting.contains(other.first);
            };
            if (std::any_of(rendering.declared.begin(), rendering.declared.end(),
                    [&](const auto& other) {
                        return blocks(other) && !movable(other) &&
                            !declares_cycle(*object, *other.first);
                    })) {
                return false;
            }
            // A type that holds it whole, or qualifies a name with it in an
            // initializer, is defined after it, and stays when that one cannot
            // move, as does a function moving with its definition that names a
            // type or such a function that cannot; one still being tried, as
            // in a cycle of calls, is not one that cannot.
            const auto qualifiers = is_type(*object) ? initializer_qualifiers(*object)
                                                     : std::set<std::string>{};
            push_holder(*object);
            auto holds_unmoved = false;
            // What it calls only declared moves after it.
            auto after_it = std::vector<const named_object*>{};
            for (const auto* other : rendering.objects) {
                if (elsewhere(*other->object)) continue;
                if (not_yet_defined(*other->object) && declared_enough(*object, *other->object)) {
                    after_it.push_back(other);
                    continue;
                }
                if (declares_cycle(*object, *other->object)) continue;
                if (not_yet_defined(*other->object) && !names_holder(other->object) &&
                    !self(self, *other) &&
                    (is_type(*other->object) ? names.contains(other->object->name) ||
                                                   qualifiers.contains(other->object->name) ||
                                                   moves_definition(*object)
                                             : moves_definition(*object) &&
                                                   moves_definition(*other->object) &&
                                                   !holders.contains(other->object))) {
                    holds_unmoved = true;
                }
            }
            pop_holder(*object);
            if (holds_unmoved) return false;
            // A constexpr function cannot call a function whose result type is
            // deduced before that function's definition: one moved already with
            // its definition, or defined where it appears, before `user`, outside
            // a namespace `user`. Otherwise only its declaration moves.
            const auto defined_before_user = [&](const auto& entry) {
                const auto& [function, in_place] = entry.second;
                const auto at = position(function->span.begin);
                if (position(user.span.begin) <= at && at < position(user.span.end)) return false;
                return (moved_objects.contains(function) &&
                        (moves_defined(*function) || is_defined_in_place(*function)) &&
                        !declared_ahead.contains(function)) ||
                    (in_place && at < position(user.span.begin));
            };
            // Nor one that calls its own name before that name's other overloads,
            // which `user` may define.
            const auto calls_later_overload = [&] {
                auto first = std::lower_bound(identifiers.begin(), identifiers.end(),
                    at(object->span.begin), [&](const auto* value, const auto& position) {
                        return at(value->span.begin) < position;
                    });
                auto calls = false;
                for (; first != identifiers.end() && at((*first)->span.begin) <= source_end(*object);
                     ++first) {
                    calls = calls || (at((*first)->span.begin) != at(object->span.begin) &&
                                      (*first)->text == object->name);
                }
                const auto [other, last] = entries.objects.equal_range(object->name);
                return calls && std::any_of(other, last, [&](const auto& item) {
                    const auto* overload = item.second.object;
                    const auto begin = position(overload->span.begin);
                    return overload != object && begin >= position(user.span.begin) &&
                        (begin < position(user.span.end) ||
                         !(moved_objects.contains(overload) && !declared_ahead.contains(overload)));
                });
            };
            const auto calls_later = object->kind == declaration_kind::function &&
                (std::ranges::any_of(names_in(rendering.text), [&](const auto& name) {
                    const auto [first, last] = deduced_functions.equal_range(name);
                    return name != object->name && !std::all_of(first, last, defined_before_user);
                }) || calls_later_overload());
            const auto declared_only =
                moves_defined(*object) && (calls_later || names_later_cpp1(*object));
            // One declared before `user` needs nothing more, nor one defined in
            // place that is declared ahead.
            if ((declared_only && position(object->span.begin) < position(user.span.begin)) ||
                (calls_later && is_defined_in_place(*object))) {
                return true;
            }
            // Nor before a function it names that is declared in place after it,
            // or moved in `user`, after it too, unless declared in a cycle.
            if (moves_defined(*object) &&
                std::ranges::any_of(names_in(rendering.text), [&](const auto& name) {
                    const auto [first, last] = unhoisted_functions.equal_range(name);
                    return name != object->name && std::any_of(first, last, [&](const auto& entry) {
                        const auto at = position(entry.second->span.begin);
                        return at >= position(user.span.begin) &&
                            !declared_in_cycle.contains(entry.second) &&
                            (!moved_objects.contains(entry.second) || at < position(user.span.end));
                    });
                })) {
                return false;
            }
            if (std::any_of(rendering.declared.begin(), rendering.declared.end(), blocks)) return false;
            if (file_scope && cpp1_between(user.span.begin.line, object->span.begin.line, *object)) {
                return false;
            }
            // A using-declaration of a function names only the overloads
            // declared before it, which a Cpp1 line between may add to.
            if (file_scope && is_function_using(*object)) {
                const auto from = user.span.begin.line;
                const auto to = object->span.begin.line;
                const auto within = [&](std::uint32_t line) {
                    return line >= from && line < to && !excludes(line, to);
                };
                const auto word = cpp1_words.find(using_declared_name(*object));
                if (std::ranges::any_of(include_lines, within) ||
                    (word != cpp1_words.end() && std::ranges::any_of(word->second, within))) {
                    return false;
                }
            }
            // A using-directive between the two, in a namespace enclosing the
            // object, moves ahead first, after the namespace aliases it names,
            // since the names it may find are looked up after it.
            auto directives = std::vector<const named_object*>{};
            // So does a copy of a Cpp1 `using namespace n;` line between them
            // that is compiled with the object, unless a region that does not
            // hold the object holds the line, which keeps the object in place.
            auto cpp1_directives = std::vector<const std::string*>{};
            for (const auto& [line, text] : cpp1_directive_lines) {
                if (!file_scope || line <= user.span.begin.line || line >= object->span.begin.line ||
                    excludes(line, object->span.begin.line)) {
                    continue;
                }
                const auto& outer = chain_of(line);
                const auto& inner = chain_of(object->span.begin.line);
                if (outer.size() > inner.size() ||
                    !std::equal(outer.begin(), outer.end(), inner.begin())) {
                    return false;
                }
                cpp1_directives.push_back(&text);
            }
            for (const auto& directive : entries.directives) {
                const auto at = position(directive.object->span.begin);
                const auto encloses = directive.path.size() <= entry.path.size() &&
                    std::equal(directive.path.begin(), directive.path.end(), entry.path.begin(),
                        [](const auto* left, const auto* right) { return left->name == right->name; });
                if (encloses && !moved_objects.contains(directive.object) &&
                    position(user.span.begin) < at && at < position(object->span.begin)) {
                    directives.push_back(&directive);
                }
            }
            for (const auto* directive : directives) {
                const auto& target = directive->object->using_name;
                const auto [first, last] = entries.objects.equal_range(target.substr(0, target.find("::")));
                for (auto other = first; other != last; ++other) {
                    const auto& alias = *other->second.object;
                    if (alias.kind == declaration_kind::namespace_node && !alias.alias.empty() &&
                        after_user(alias) && !self(self, other->second)) {
                        return false;
                    }
                }
            }
            for (const auto* directive : directives) {
                auto text = line_text{};
                for (const auto* space : directive->path) {
                    text += namespace_head(space->name) + " { ";
                }
                text.append(render(*directive->object));
                for (std::size_t level = 0; level < directive->path.size(); ++level) text += " }";
                emit(*directive->object, std::move(text));
                moved_objects.insert(directive->object);
            }
            for (const auto* text : cpp1_directives) emit(*object, line_text{*text});
            auto wrapped = line_text{};
            // A function's named return struct is declared with it, unless that
            // declaration is emitted already.
            for (const auto* space : entry.path) {
                wrapped += namespace_head(space->name) + " { ";
            }
            if (moves_defined(*object) && !declared_only &&
                object->scope != declaration_scope::type_scope &&
                position(object->span.begin) >= position(user.span.begin)) {
                wrapped += render_named_return_struct(*object, false, {}, returns_space);
            }
            wrapped.append(declared_only ? render(*object)
                : declared_in_cycle.contains(object) ? render_declaration(*object, expression_options)
                : line_text{rendering.text});
            for (std::size_t level = 0; level < entry.path.size(); ++level) wrapped += " }";
            emit(*object, std::move(wrapped));
            moved_objects.insert(object);
            moved_before.emplace(object, &user);
            if (declared_only) declared_ahead.insert(object);
            moved = true;
            for (const auto* other : after_it) static_cast<void>(self(self, *other));
            return true;
        };
        auto named = std::vector<const named_object*>{};
        auto names = names_in(rendered);
        // A function names itself, as the identifiers of its declaration do
        // unless it is an operator.
        if (user.kind == declaration_kind::function) names.insert(user.name);
        else if (user.kind == declaration_kind::object || is_type(user)) {
            const auto own = own_names(user, rendered);
            std::erase_if(names, [&](const auto& name) { return own.contains(name); });
        }
        names.merge(defined_operators(defined_operators, user));
        // Checking a constraint evaluates what the concepts it names use, and
        // naming a type template may evaluate its template parameter defaults
        // and checks its constraints, so what they name moves before `user`
        // too.
        auto expanded = std::set<const ir_declaration*>{};
        for (auto pending = std::vector<std::string>(names.begin(), names.end()); !pending.empty();) {
            const auto name = std::move(pending.back());
            pending.pop_back();
            for (auto [entry, last] = entries.declared.equal_range(name); entry != last; ++entry) {
                const auto& value = *entry->second;
                if ((!is_concept(value) && !is_type(value)) || !expanded.insert(&value).second) {
                    continue;
                }
                const auto add = [&](std::string_view part) {
                    if (std::ranges::none_of(value.template_parameters,
                            [&](const auto& parameter) { return parameter.name == part; }) &&
                        names.emplace(part).second) {
                        pending.emplace_back(part);
                    }
                    return false;
                };
                if (is_concept(value)) {
                    names_any(value, add);
                    continue;
                }
                auto defaults = template_head_names(value);
                for (const auto& parameter : value.template_parameters) {
                    add_type_names(parameter.default_type, defaults);
                    add_identifiers(parameter.default_value.tree().tokens, defaults);
                }
                for (const auto& text : defaults) {
                    for (std::size_t begin = 0; begin < text.size();) {
                        const auto end = std::min(text.find("::", begin), text.size());
                        add(std::string_view{text}.substr(begin, end - begin));
                        begin = end + 2;
                    }
                }
            }
        }
        // The text of a namespace is that of its members.
        const auto* user_space = is_namespace(user) ? &user : nullptr;
        const auto owner = list_owners.find(&members);
        const auto* own_space = owner == list_owners.end() ? nullptr : owner->second;
        for (const auto& name : names) {
            for (auto [entry, last] = entries.objects.equal_range(name); entry != last; ++entry) {
                const auto& value = *entry->second.object;
                const auto& path = entry->second.path;
                if (not_yet_defined(value) && !declared_enough(user, value) &&
                    !elsewhere(value) &&
                    may_name_in(rendered, name, path.empty() ? own_space : path.back(), user_space)) {
                    named.push_back(&entry->second);
                }
            }
        }
        std::sort(named.begin(), named.end(), [&](const auto* left, const auto* right) {
            return position(left->object->span.begin) < position(right->object->span.begin);
        });
        auto failed = std::vector<const named_object*>{};
        for (const auto* entry : named) {
            if (!try_move(try_move, *entry)) failed.push_back(entry);
        }
        // One tried while what it names was still being tried may move now.
        if (moved && !failed.empty()) {
            std::erase_if(visiting, [&](const auto* value) { return !moved_objects.contains(value); });
            for (const auto* entry : failed) static_cast<void>(try_move(try_move, *entry));
        }
        return moved;
    };
    auto render_type_definitions = [&](const auto& self, const ir_declaration& declaration)
        -> line_text {
        if (is_defined_in_place(declaration)) {
            return render_declaration(declaration, expression_options);
        }
        if (declaration.kind == declaration_kind::function) {
            return is_hoisted_function(declaration) || declared_at_definition.contains(&declaration)
                ? std::string{} : function_declaration(declaration);
        }
        if (is_concept(declaration)) {
            return late_concepts.contains(declaration.name)
                ? render_declaration(declaration, expression_options) : line_text{};
        }
        if (constants_defined_late.contains(&declaration) ||
            declared_at_definition.contains(&declaration)) {
            return {};
        }
        if (is_deferred_object(declaration)) {
            const auto name = render_name(declaration.name);
            return "extern " + (declaration.is_lazy
                ? render_lazy_declarator(declaration.type, name)
                : render_cpp1_type_declaration(declaration.type, name)) + ";";
        }
        if (is_namespace(declaration)) {
            auto result = line_text{namespace_head(declaration.name) + " {"};
            auto empty = true;
            // Each member begins on its source line, unless that is not after the
            // last line named so far (a generated member shares its source's line).
            auto last_line = declaration.span.begin.line;
            for (std::size_t index = 0; index < declaration.members.size(); ++index) {
                const auto& member = declaration.members[index];
                if (moved_objects.contains(&member)) continue;
                auto rendered = self(self, member);
                if (rendered.empty()) continue;
                const auto moved = move_named_objects(declaration.members, index, rendered, false,
                    [&](const ir_declaration& object) { return self(self, object); },
                    [&](const ir_declaration& object, line_text text) {
                        result += "\n";
                        result.begin_line(object.span.begin.line, object.span.end.line);
                        result.append(std::move(text));
                    });
                // A using-declaration waits for the functions it names, here
                // in its namespaces inside this one.
                for (auto pending = waiting_usings.begin(); pending != waiting_usings.end();) {
                    const auto inside = std::ranges::find(pending->path, &declaration);
                    if (inside == pending->path.end() ||
                        is_late_using(*pending->declaration, member.span.begin,
                                      is_namespace(member) ? &member : nullptr)) {
                        ++pending;
                        continue;
                    }
                    auto text = line_text{};
                    for (auto space = inside + 1; space != pending->path.end(); ++space) {
                        text += namespace_head((*space)->name) + " { ";
                    }
                    text.append(std::move(pending->text));
                    for (auto space = inside + 1; space != pending->path.end(); ++space) text += " }";
                    result += "\n";
                    result.begin_line(pending->declaration->span.begin.line);
                    result.append(std::move(text));
                    late_usings.erase(pending->declaration);
                    pending = waiting_usings.erase(pending);
                }
                // A function that moved its own definition ahead is declared by it.
                if (moved_objects.contains(&member)) {
                    empty = false;
                    continue;
                }
                if (is_late_using(member)) {
                    late_usings.insert(&member);
                    waiting_usings.push_back({&member, using_paths[&member], std::move(rendered)});
                    continue;
                }
                result += "\n";
                if (moved) result.begin_line(member.span.begin.line, member.span.end.line);
                else if (member.span.begin.line > last_line) result.begin_line(member.span.begin.line);
                const auto first = result.pieces().size() - 1;
                result.append(std::move(rendered));
                for (auto piece = first; piece < result.pieces().size(); ++piece) {
                    last_line = std::max(last_line, result.pieces()[piece].line);
                }
                empty = false;
            }
            if (empty) return {};
            result += "\n}";
            return result;
        }
        auto result = line_text{};
        if (is_declared_at_definition(declaration)) {
            result += render_template_prefix(declaration, &scopes) +
                render_constraint(declaration, &scopes) + "struct " + render_name(declaration.name) +
                ";\n";
        }
        result.append(render_declaration(declaration, expression_options,
                                         member_mode::declaration));
        if (is_type(declaration)) {
            render_nested_types_defined_after(declaration, expression_options,
                                              member_mode::declaration, result);
            render_named_return_structs_defined_after(declaration, expression_options, result);
            auto aliases = std::vector<line_chunk>{};
            render_out_of_line_members(declaration, expression_options, aliases, true);
            // The functions read the aliases.
            std::ranges::stable_partition(aliases, [](const line_chunk& chunk) {
                return chunk.declaration->kind != declaration_kind::function;
            });
            for (auto& alias : aliases) {
                result += "\n";
                result.begin_line(alias.line, alias.end_line);
                result.append(std::move(alias.text));
            }
        }
        return result;
    };
    auto has_out_of_line_members = [&](const auto& self, const ir_declaration& declaration)
        -> bool {
        return is_type(declaration) &&
            std::any_of(declaration.members.begin(), declaration.members.end(),
                [&](const auto& member) {
                    return is_defined_out_of_line(member, expression_options) || member.is_lazy ||
                        (is_alias_defined_out_of_line(declaration, member) &&
                         !aliases_defined_early.contains(&member)) ||
                        self(self, member);
                });
    };
    auto is_definition = [&](const ir_declaration& declaration) {
        return is_phase2(declaration) ||
            has_out_of_line_members(has_out_of_line_members, declaration);
    };
    auto render_function_definitions = [&](const auto& self, const ir_declaration& declaration,
                                           std::vector<line_chunk>& result) -> void {
        if (is_type(declaration)) {
            render_out_of_line_members(declaration, expression_options, result);
        }
        else if (is_phase2(declaration)) {
            auto options = expression_options;
            auto text = line_text{};
            if (declaration.kind == declaration_kind::function &&
                declared_at_definition.contains(&declaration)) {
                options.first_declaration = true;
                text += render_named_return_struct(declaration, false, {}, returns_space);
            }
            text.append(render_declaration(declaration, options));
            result.push_back({declaration.span.begin.line, std::move(text),
                              declaration.span.end.line, &declaration});
        }
        else if (is_namespace(declaration) && contains(contains, declaration, is_definition)) {
            result.push_back({declaration.span.begin.line,
                              namespace_head(declaration.name) + " {", 0, &declaration});
            for (const auto& member : declaration.members) self(self, member, result);
            result.push_back({declaration.span.end.line, "}", 0, nullptr, true});
        }
    };
    // What `select` renders for the declarations in `declaration`, its
    // namespaces and its types, in the namespaces that enclose them.
    auto render_selected = [&](const auto& self, const ir_declaration& declaration,
                               const auto& select, std::vector<line_chunk>& result) -> void {
        if (is_namespace(declaration)) {
            const auto size = result.size();
            result.push_back({declaration.span.begin.line,
                              namespace_head(declaration.name) + " {"});
            for (const auto& member : declaration.members) self(self, member, select, result);
            if (result.size() == size + 1) result.pop_back();
            else result.push_back({declaration.span.end.line, "}"});
            return;
        }
        if (auto text = select(declaration); !text.empty()) {
            result.push_back({declaration.span.begin.line, std::move(text),
                              declaration.span.end.line});
        }
        if (is_type(declaration)) {
            for (const auto& member : declaration.members) self(self, member, select, result);
        }
    };

    auto emit_line = [&](std::uint32_t line_number, line_text text, std::uint32_t end_line = 0) {
        output.add_line(line_number, std::move(text), end_line);
    };
    // Each piece of a declaration emitted where the copied source lines do not
    // put it in the regions that enclose the declaration is emitted in them,
    // entered and left by copies of their directives.
    const auto code_begin = code_begin_index(source);
    const auto top_index = prologue ? prologue->end : code_begin;
    // The regions that enclose every declaration, as a header guard does.
    const auto& ambient = top_index < regions.line_chains.size()
        ? regions.chains[regions.line_chains[top_index]] : regions.chains.front();
    const auto chain_at = [&](std::uint32_t line) -> const std::vector<std::size_t>& {
        if (line == 0 || line > regions.line_chains.size()) return ambient;
        return regions.chains[regions.line_chains[line - 1]];
    };
    // The lines from the first that ends one of those, such as a header
    // guard's `#endif`, are copied after the definitions.
    auto tail_index = source.lines().size();
    for (const auto region : ambient) {
        tail_index = std::min<std::size_t>(tail_index, regions.regions[region].end - 1);
    }
    // The regions the output is in: `base` by the source lines copied, and
    // `entered` by copies of directives.
    const auto* base = &ambient;
    auto entered = std::vector<std::size_t>{};
    // The regions of `base` while a declaration moved out of some of them is
    // emitted, and the ones `base` keeps then.
    const std::vector<std::size_t>* suspended = nullptr;
    auto kept = std::vector<std::size_t>{};
    // A copy of a directive begins at its `#`, without the comment before it.
    const auto copy_directive = [&](std::uint32_t line) {
        auto index = std::size_t{line} - 1;
        emit_line(line, std::string{directive_text(source, index)});
        while (continues_line(source, ++index)) {
            output.add_verbatim_line(static_cast<std::uint32_t>(index + 1), source.lines()[index].text);
        }
    };
    const auto leave_regions = [&](std::size_t keep = 0) {
        for (; entered.size() > keep; entered.pop_back()) {
            const auto closing = regions.regions[entered.back()].closing;
            if (closing != 0) copy_directive(closing);
            else output.add_raw("#endif\n");
        }
    };
    // Enters the regions that enclose source line `line` beyond `base`, after
    // leaving the others entered. A later branch of an entered group, or a
    // later point in an entered push region, is entered by the directives
    // between.
    const auto enter_regions = [&](std::uint32_t line) {
        const auto& chain = chain_at(line);
        auto depth = std::size_t{0};
        while (depth < base->size() && depth < chain.size() && chain[depth] == (*base)[depth]) {
            ++depth;
        }
        auto keep = std::size_t{0};
        while (keep < entered.size() && depth + keep < chain.size() &&
               chain[depth + keep] == entered[keep]) {
            ++keep;
        }
        if (keep < entered.size() && depth + keep < chain.size()) {
            leave_regions(keep + 1);
            // The directive lines that enter the region needed after those
            // that enter the one entered, when it continues that one.
            auto lines = std::vector<std::uint32_t>{};
            auto at = chain[depth + keep];
            for (; at != directive_region::none && at != entered[keep];
                 at = regions.regions[at].previous) {
                lines.push_back(regions.regions[at].line);
            }
            if (at != directive_region::none && !lines.empty()) {
                for (auto line = lines.rbegin(); line != lines.rend(); ++line) copy_directive(*line);
                entered[keep] = chain[depth + keep];
                ++keep;
            }
        }
        leave_regions(keep);
        for (auto index = depth + keep; index < chain.size(); ++index) {
            for (const auto opening : regions.opening(chain[index])) copy_directive(opening);
            entered.push_back(chain[index]);
        }
    };

    // Leaves the regions of `base` that do not enclose source line `line`, by
    // copies of their closing directives, until `resume_regions`.
    const auto suspend_regions = [&](std::uint32_t line) {
        const auto& chain = chain_at(line);
        const auto shared = static_cast<std::size_t>(
            std::ranges::mismatch(*base, chain).in1 - base->begin());
        if (shared == base->size()) return;
        leave_regions();
        for (auto index = base->size(); index > shared; --index) {
            const auto closing = regions.regions[(*base)[index - 1]].closing;
            if (closing != 0) copy_directive(closing);
            else output.add_raw("#endif\n");
        }
        if (suspended == nullptr) {
            suspended = base;
            kept.assign(base->begin(), base->begin() + static_cast<std::ptrdiff_t>(shared));
            base = &kept;
        }
        else {
            kept.resize(shared);
        }
    };
    const auto resume_regions = [&]() {
        if (suspended == nullptr) return;
        leave_regions();
        for (auto index = kept.size(); index < suspended->size(); ++index) {
            for (const auto opening : regions.opening((*suspended)[index])) copy_directive(opening);
        }
        base = std::exchange(suspended, nullptr);
    };

    auto line_number_at = [](std::size_t index) -> std::uint32_t {
        return static_cast<std::uint32_t>(index + 1);
    };
    auto emit_preamble = [&]() {
        const auto begin = code_begin;
        for (auto index = leading_end; index < begin; ++index) {
            const auto& line = source.lines()[index];
            if (line.category != source_category::preprocessor &&
                line.category != source_category::import) {
                continue;
            }
            if (continues_line(source, index)) {
                output.add_verbatim_line(line_number_at(index), line.text);
                continue;
            }
            // From its `#`, as the comment lines before it are not copied.
            const auto text = std::string_view{line.text}.substr(line.code_offset);
            const auto header = whole_include_header(text);
            if (!header.empty() && output.has_include(header)) continue;
            emit_line(line_number_at(index), lowering_detail::cpp1_include_line(text));
        }
    };
    emit_preamble();
    if (prologue) {
        for (auto index = prologue->fragment_begin; index < prologue->end; ++index) {
            const auto& line = source.lines()[index];
            if (line.category == source_category::empty ||
                line.category == source_category::comment) {
                continue;
            }
            if (continues_line(source, index)) {
                output.add_verbatim_line(line_number_at(index), line.text);
                continue;
            }
            const auto header = whole_include_header(line.text);
            if (!header.empty() && output.has_include(header)) continue;
            emit_line(line_number_at(index), line.text);
        }
    }
    // The written function or lambda most nearly enclosing each lambda; a
    // generated member spans its whole type.
    const auto key = [](source_position position) { return std::pair{position.line, position.column}; };
    const auto encloses = [&](const ir_declaration& outer, const ir_declaration& inner) {
        return &outer != &inner && key(outer.span.begin) <= key(inner.span.begin) &&
            key(inner.span.end) <= key(outer.span.end);
    };
    auto functions = std::vector<const ir_declaration*>{lambda_declarations};
    const auto collect_functions = [&](const auto& self, const ir_declaration& declaration) -> void {
        if (declaration.kind == declaration_kind::function && !declaration.is_generated) {
            functions.push_back(&declaration);
        }
        for (const auto& member : declaration.members) self(self, member);
    };
    for (const auto& declaration : program.declarations) collect_functions(collect_functions, declaration);
    // Spans nest, so a sweep in source order keeps on `open` the functions
    // whose spans may enclose the next one, innermost last.
    auto innermost_enclosing = std::unordered_map<const ir_declaration*, const ir_declaration*>{};
    {
        auto ordered = functions;
        std::ranges::stable_sort(ordered, [&](const auto* left, const auto* right) {
            return key(left->span.begin) != key(right->span.begin)
                ? key(left->span.begin) < key(right->span.begin)
                : key(right->span.end) < key(left->span.end);
        });
        auto open = std::vector<const ir_declaration*>{};
        for (const auto* candidate : ordered) {
            while (!open.empty() && key(open.back()->span.end) < key(candidate->span.begin)) {
                open.pop_back();
            }
            if (is_function_expression_name(candidate->name)) {
                const auto outer = std::find_if(open.rbegin(), open.rend(),
                    [&](const auto* value) { return encloses(*value, *candidate); });
                innermost_enclosing.emplace(candidate, outer == open.rend() ? nullptr : *outer);
            }
            open.push_back(candidate);
        }
    }
    const auto enclosing_function = [&](const ir_declaration& lambda) {
        const auto found = innermost_enclosing.find(&lambda);
        return found == innermost_enclosing.end() ? nullptr : found->second;
    };
    const auto in_default_argument = [&](const ir_declaration& lambda) {
        const auto* innermost = enclosing_function(lambda);
        return innermost != nullptr && std::ranges::any_of(
            innermost->parameters, [&](const parameter& value) {
                return std::ranges::any_of(value.default_value.tree().tokens,
                    [&](const auto& token) { return token.text == lambda.name; });
            });
    };
    // A lambda in a member function with `this`, directly or in other
    // lambdas, captures `this`; a default argument cannot.
    const auto in_member_with_this = [&](const ir_declaration& lambda) {
        const auto* inner = &lambda;
        const auto* innermost = enclosing_function(lambda);
        while (innermost != nullptr && !in_default_argument(*inner) &&
               is_function_expression_name(innermost->name)) {
            inner = innermost;
            innermost = enclosing_function(*inner);
        }
        return innermost != nullptr && !in_default_argument(*inner) &&
            innermost->scope == declaration_scope::type_scope && receiver(*innermost) != nullptr;
    };
    // Whether every base of `type`, and of its bases, is a type declared here,
    // whose members lookup finds.
    const auto bases_known = [&](const scope_model::entry& type) {
        auto pending = std::vector<const scope_model::entry*>{&type};
        for (auto index = std::size_t{0}; index < pending.size(); ++index) {
            if (index == 16) return false;
            for (const auto& base : pending[index]->bases) {
                auto name = std::string{base.is_global ? "::" : ""};
                for (const auto& component : base.components) {
                    name += (name.empty() || name == "::" ? "" : "::") + component.identifier;
                }
                const auto* found = name.empty() ? nullptr
                    : scopes.lookup(name, {pending[index]->scope, pending[index]->ordinal});
                if (found != nullptr) found = scopes.resolve(*found);
                if (found == nullptr || found->kind != scope_model::entry_kind::type) return false;
                pending.push_back(found);
            }
        }
        return true;
    };
    // A lambda in a member function with `this` captures `this` when its text,
    // its interpolations and the captures of the lambdas nested in it
    // included, names `this`, a non-static data member or member function of
    // a type, or a name that a base not declared here may declare, outside an
    // unevaluated operand. A name after `.` that is not called, or that the
    // call makes a member call, names a member of that object. Its own
    // captures are evaluated outside it, and its text has none.
    const auto captures_this = [&](const ir_declaration& lambda) {
        if (!in_member_with_this(lambda)) return false;
        if (lambda.is_generated) return true;
        const auto* type = scopes.enclosing_type(scopes.inside(lambda.symbol));
        if (type == nullptr) return true;
        const auto known = bases_known(*type);
        const auto names_member = [&](std::string_view text, source_position position) {
            const auto* found = scopes.lookup(text, scopes.at(position));
            if (found != nullptr) found = scopes.resolve(*found);
            if (found == nullptr) return !known;
            const auto* owner = scopes.enclosing_type({found->scope, found->ordinal});
            if (owner == nullptr || !scopes.declared_in(*found, *owner)) return false;
            return found->kind == scope_model::entry_kind::function
                ? scopes.overload_has_this(*found)
                : found->kind == scope_model::entry_kind::object && !found->is_static_or_alias;
        };
        const auto needs_this = [&](const token& value) {
            if (value.text == "this") return true;
            if (value.kind != token_kind::identifier) return false;
            if (const auto* nested = value.text != lambda.name
                    ? find_function_expression(input.function_expressions, value.text) : nullptr) {
                for (const auto& capture : nested->captures) {
                    const auto& tokens = capture.expression.tree().tokens;
                    for (auto index = std::size_t{0}; index < tokens.size(); ++index) {
                        if (tokens[index].text == "this") return true;
                        if (tokens[index].kind != expression_token_kind::identifier) continue;
                        if (names_member(tokens[index].text,
                                         capture.expression.position_of(index)
                                             .value_or(value.span.begin))) {
                            return true;
                        }
                    }
                }
                return false;
            }
            return names_member(value.text, value.span.begin);
        };
        // Whether a token of [begin, end), each `token_of(iterator)`, needs `this`.
        auto pending = std::vector<token>{};
        const auto scan = [&](auto begin, auto end, auto token_of) {
            // `x.f(args)`, with `call` at its `(`, is the member call when `f`
            // finds only member functions with `this` that do not take `x, args`.
            const auto only_member_calls = [&](const token& value, auto call) {
                if (token_of(call).text != "(") return false;
                auto count = std::size_t{1};
                auto depth = 0;
                auto empty = true;
                for (auto current = std::next(call); current != end; ++current) {
                    const auto& text = token_of(current).text;
                    if (depth == 0 && (text == ")" || text == "]" || text == "}")) break;
                    if (text == "(" || text == "[" || text == "{") ++depth;
                    else if (text == ")" || text == "]" || text == "}") --depth;
                    else if (depth == 0 && text == "...") return false;
                    if (depth == 0 && text == ",") {
                        empty = true;
                        continue;
                    }
                    if (empty) ++count;
                    empty = false;
                }
                const auto* found = scopes.lookup(value.text, scopes.at(value.span.begin));
                if (found != nullptr) found = scopes.resolve(*found);
                return found != nullptr && scopes.no_member_takes(*found, count);
            };
            for (auto current = begin; current != end; ++current) {
                const auto& value = token_of(current);
                const auto next = std::next(current);
                if (current != begin && token_of(std::prev(current)).text == "." &&
                    (next == end ||
                     (token_of(next).text != "(" && token_of(next).text != "<") ||
                     only_member_calls(value, next))) {
                    continue;
                }
                // An unevaluated operand needs no capture.
                if (next != end && token_of(next).text == "(" &&
                    (value.text == "decltype" || value.text == "type_of" ||
                     value.text == "sizeof" || value.text == "alignof" ||
                     value.text == "noexcept")) {
                    current = next;
                    for (auto depth = 0; current != end; ++current) {
                        const auto& text = token_of(current).text;
                        depth += text == "(" ? 1 : text == ")" ? -1 : 0;
                        if (depth == 0) break;
                    }
                    if (current == end) break;
                    continue;
                }
                if (needs_this(value)) return true;
                if (value.kind == token_kind::string_literal) pending.push_back(value);
            }
            return false;
        };
        const auto first = std::lower_bound(source_tokens.begin(), source_tokens.end(),
            at(lambda.span.begin), [&](const token* value, const auto& position) {
                return at(value->span.begin) < position;
            });
        const auto last = std::upper_bound(first, source_tokens.end(),
            at(lambda.span.end), [&](const auto& position, const token* value) {
                return position < at(value->span.begin);
            });
        if (scan(first, last, [](auto current) -> const token& { return **current; })) {
            return true;
        }
        for (auto index = std::size_t{0}; index < pending.size(); ++index) {
            for (auto& part : parser_detail::interpolation_tokens(pending[index])) {
                if (scan(part.begin(), part.end(),
                         [](auto current) -> const token& { return *current; })) {
                    return true;
                }
            }
        }
        return false;
    };
    // The first lambda of each name.
    auto lambdas_named = std::unordered_map<std::string_view, const ir_declaration*>{};
    for (const auto* lambda : lambda_declarations) lambdas_named.emplace(lambda->name, lambda);
    for (const auto& expression : input.function_expressions) {
        const auto declaration = lambdas_named.find(expression.name);
        if (expression.captures.empty() && declaration != lambdas_named.end() &&
            !captures_this(*declaration->second)) {
            capture_free_lambdas.insert(expression.name);
        }
    }
    const auto unsafe_blocks = options.experiments.enabled("unsafe")
        ? ir_detail::unsafe_spans(program.declarations) : std::vector<source_span>{};
    // The captures of a function expression known to be integers in its body,
    // where a function expression nested in it reads them.
    auto integer_captures = std::unordered_map<const ir_declaration*, std::vector<std::string>>{};
    const auto integer_captures_in = [&](const auto& self, const ir_declaration& lambda)
        -> const std::vector<std::string>& {
        if (const auto found = integer_captures.find(&lambda); found != integer_captures.end()) {
            return found->second;
        }
        auto known = std::vector<std::string>{};
        const auto* expression = find_function_expression(input.function_expressions, lambda.name);
        if (expression_options.check_arithmetic && expression != nullptr &&
            expression_options.scopes != nullptr) {
            auto outside = options_at(expression_options,
                                      expression_options.scopes->outside(lambda.symbol));
            const auto* enclosing = enclosing_function(lambda);
            if (enclosing != nullptr && is_function_expression_name(enclosing->name)) {
                outside.integer_captures = self(self, *enclosing);
            }
            for (const auto& capture : expression->captures) {
                if (is_known_integer(capture.expression, outside)) known.push_back(capture.name);
            }
        }
        return integer_captures.emplace(&lambda, std::move(known)).first->second;
    };
    const auto render_lambda = [&](const std::string& name) -> std::optional<rendered_lambda> {
        if (!is_function_expression_name(name)) return std::nullopt;
        const auto declaration = lambdas_named.find(name);
        const auto* expression = find_function_expression(input.function_expressions, name);
        if (declaration == lambdas_named.end() || expression == nullptr) return std::nullopt;
        // Everything lexically inside an `unsafe` block is unchecked.
        auto lambda_options = expression_options;
        // Captures of `that` move at its last uses in the enclosing function.
        if (const auto* enclosing = enclosing_function(*declaration->second);
            enclosing != nullptr && lambda_options.plan != nullptr) {
            lambda_options.that_last_uses = lambda_options.plan->that_last_uses_in(enclosing->symbol);
        }
        const auto& lambda = *declaration->second;
        if (const auto* enclosing = enclosing_function(lambda);
            enclosing != nullptr && is_function_expression_name(enclosing->name)) {
            lambda_options.integer_captures = integer_captures_in(integer_captures_in, *enclosing);
        }
        const auto unsafe = ir_detail::inside_any(unsafe_blocks, lambda.span);
        if (unsafe) disable_runtime_checks(lambda_options);
        // Captures outside any function body, or in a default argument, are nonlocal.
        lambda_options.nonlocal = enclosing_function(lambda) == nullptr ||
            in_default_argument(lambda);
        const auto checks = runtime_checks_scope{
            unsafe ? runtime_checks{false, false, false, false, false} : runtime_checks{}};
        return rendered_lambda{render_function_expression(lambda, *expression, lambda_options,
                                                          captures_this(lambda)),
                               lambda.span.end.line - lambda.span.begin.line};
    };
    // The concepts in source order, each after the later ones it names, in its
    // namespaces.
    auto concepts = std::vector<std::pair<const ir_declaration*,
                                          std::vector<const ir_declaration*>>>{};
    {
        auto path = std::vector<const ir_declaration*>{};
        const auto collect = [&](const auto& self, const ir_declaration& declaration) -> void {
            if (is_concept(declaration) && !late_concepts.contains(declaration.name)) {
                concepts.emplace_back(&declaration, path);
            }
            if (!is_namespace(declaration)) return;
            path.push_back(&declaration);
            for (const auto& member : declaration.members) self(self, member);
            path.pop_back();
        };
        for (const auto& declaration : program.declarations) collect(collect, declaration);
    }
    auto concepts_named = std::multimap<std::string, std::size_t>{};
    for (std::size_t index = 0; index < concepts.size(); ++index) {
        concepts_named.emplace(concepts[index].first->name, index);
    }
    auto emitted_concepts = std::set<const ir_declaration*>{};
    const auto emit_concept = [&](const auto& self, const ir_declaration& concept_declaration,
                                  const std::vector<const ir_declaration*>& path) -> void {
        if (!emitted_concepts.insert(&concept_declaration).second) return;
        const auto level = ordering_level{concept_declaration};
        auto text = render_declaration(concept_declaration, expression_options);
        for (const auto& name : names_in(text)) {
            for (auto [entry, last] = concepts_named.equal_range(name); entry != last; ++entry) {
                const auto& [other, other_path] = concepts[entry->second];
                self(self, *other, other_path);
            }
        }
        auto result = line_text{};
        const auto line = concept_declaration.span.begin.line;
        result.begin_line(line, line);
        for (const auto* space : path) result += namespace_head(space->name) + " { ";
        result.append(std::move(text));
        for (std::size_t level = 0; level < path.size(); ++level) result += " }";
        result += "\n";
        enter_regions(line);
        output.add_raw(std::move(result));
    };
    // A namespace-scope type alias or `==` constant that a concept or the
    // template head or `requires` clause of a type names is defined after the
    // type declarations, before those, with the aliases and constants it
    // names, when no Cpp1 line before it may declare what it names and it
    // names no other object, function or Cpp1 declaration, nor a type
    // declared after it, and, if a constant, no type.
    struct early_entry final {
        const ir_declaration* declaration = nullptr;
        std::vector<const ir_declaration*> path;
    };
    auto early_candidates = std::multimap<std::string, early_entry>{};
    auto types_declared_late = std::set<std::string>{};
    {
        auto path = std::vector<const ir_declaration*>{};
        const auto collect = [&](const auto& self, const ir_declaration& declaration) -> void {
            if ((declaration.kind == declaration_kind::type ||
                 declaration.kind == declaration_kind::object) && !declaration.alias.empty()) {
                early_candidates.emplace(declaration.name, early_entry{&declaration, path});
            }
            if (is_type(declaration) && (is_constrained_type(declaration) ||
                    has_late_head(declaration) || is_declared_at_definition(declaration) ||
                    std::ranges::any_of(declaration.template_parameters,
                        [](const auto& parameter) { return parameter.has_default(); }))) {
                types_declared_late.insert(declaration.name);
            }
            if (!is_namespace(declaration)) return;
            path.push_back(&declaration);
            for (const auto& member : declaration.members) self(self, member);
            path.pop_back();
        };
        for (const auto& declaration : program.declarations) collect(collect, declaration);
    }
    // Whether the type alias `alias` names a type declared here, directly or
    // through other aliases, whose members it then needs complete.
    const auto aliases_type_here = [&](const auto& self, const ir_declaration& alias,
                                       int depth) -> bool {
        if (depth > 16) return true;
        for (const auto& name : names_in(render_type_definitions(render_type_definitions, alias))) {
            if (name == alias.name) continue;
            if (type_names.contains(name)) return true;
            for (auto [other, last] = early_candidates.equal_range(name); other != last; ++other) {
                const auto& named = *other->second.declaration;
                if (named.kind == declaration_kind::type && self(self, named, depth + 1)) return true;
            }
        }
        return false;
    };
    // Each with whether it is defined early; one being decided is not.
    auto early = std::map<const ir_declaration*, bool>{};
    const auto is_early = [&](const auto& self, const ir_declaration& declaration) -> bool {
        if (const auto found = early.find(&declaration); found != early.end()) {
            return found->second;
        }
        early[&declaration] = false;
        const auto level = ordering_level{declaration};
        if (cpp1_between(static_cast<std::uint32_t>(code_begin + 1),
                         declaration.span.begin.line, declaration)) {
            return false;
        }
        const auto is_alias_type = declaration.kind == declaration_kind::type;
        const auto text = render_type_definitions(render_type_definitions, declaration);
        // `Z::m`, or an expression, `decltype(Z())`, needs a type `Z` complete.
        const auto needs_complete = [&](const std::string& name) {
            return names_member_of(text, name) || declaration.alias.find('(') != std::string::npos;
        };
        for (const auto& name : names_in(text)) {
            if (name == declaration.name) continue;
            // A using-declaration of the name is emitted in place.
            if (using_names.contains(name)) return false;
            const auto [first, last] = early_candidates.equal_range(name);
            if (first != last) {
                // Also through an alias `Z` of a type declared here.
                if (needs_complete(name) && std::any_of(first, last, [&](const auto& entry) {
                        const auto& named = *entry.second.declaration;
                        return named.kind == declaration_kind::type &&
                            aliases_type_here(aliases_type_here, named, 0);
                    })) {
                    return false;
                }
                if (std::any_of(first, last,
                        [&](const auto& entry) { return self(self, *entry.second.declaration); })) {
                    continue;
                }
                return false;
            }
            if (concept_names.contains(name) || types_declared_late.contains(name) ||
                unhoisted_names.contains(name) || function_names.contains(name) ||
                (type_names.contains(name) && (!is_alias_type || needs_complete(name)))) {
                return false;
            }
        }
        return early[&declaration] = true;
    };
    const auto emit_early = [&](const auto& self, const early_entry& entry) -> void {
        const auto& declaration = *entry.declaration;
        if (moved_objects.contains(&declaration) || !is_early(is_early, declaration)) return;
        moved_objects.insert(&declaration);
        early_objects.insert(&declaration);
        const auto level = ordering_level{declaration};
        auto text = render_type_definitions(render_type_definitions, declaration);
        for (const auto& name : names_in(text)) {
            if (name == declaration.name) continue;
            for (auto [other, last] = early_candidates.equal_range(name); other != last; ++other) {
                self(self, other->second);
            }
        }
        auto result = line_text{};
        result.begin_line(declaration.span.begin.line, declaration.span.end.line);
        for (const auto* space : entry.path) result += namespace_head(space->name) + " { ";
        result.append(std::move(text));
        for (std::size_t level = 0; level < entry.path.size(); ++level) result += " }";
        result += "\n";
        enter_regions(declaration.span.begin.line);
        output.add_raw(std::move(result));
    };
    const auto emit_early_named = [&](const std::set<std::string>& names) {
        for (const auto& name : names) {
            for (auto [entry, last] = early_candidates.equal_range(name); entry != last; ++entry) {
                emit_early(emit_early, entry->second);
            }
        }
    };
    // The using-directives emitted first, after the namespaces they may name.
    if (!early_directives.empty()) {
        const auto declare = [&](const auto& self, const ir_declaration& declaration) -> std::string {
            auto inner = std::string{};
            for (const auto& member : declaration.members) {
                if (is_namespace(member)) inner += self(self, member);
            }
            return inner.empty() && !directive_namespaces.contains(declaration.name)
                ? std::string{} : namespace_head(declaration.name) + " { " + inner + "} ";
        };
        auto namespaces = std::string{};
        for (const auto& declaration : program.declarations) {
            if (is_namespace(declaration)) namespaces += declare(declare, declaration);
        }
        if (!namespaces.empty()) output.add_raw(namespaces + "\n");
        const auto emit_directives = [&](const auto& self, const ir_declaration& declaration,
                                         std::vector<const ir_declaration*>& path) -> void {
            if (early_directives.contains(&declaration)) {
                moved_objects.insert(&declaration);
                auto result = line_text{};
                result.begin_line(declaration.span.begin.line, declaration.span.end.line);
                for (const auto* space : path) result += namespace_head(space->name) + " { ";
                result += render_using(declaration.using_name);
                for (std::size_t level = 0; level < path.size(); ++level) result += " }";
                result += "\n";
                enter_regions(declaration.span.begin.line);
                output.add_raw(std::move(result));
            }
            if (!is_namespace(declaration)) return;
            path.push_back(&declaration);
            for (const auto& member : declaration.members) self(self, member, path);
            path.pop_back();
        };
        auto path = std::vector<const ir_declaration*>{};
        for (const auto& declaration : program.declarations) {
            emit_directives(emit_directives, declaration, path);
        }
    }
    // Emits a top-level declaration's piece in its regions.
    const auto emit_in_regions = [&](const ir_declaration& declaration, line_text text) {
        if (text.empty()) return;
        enter_regions(declaration.span.begin.line);
        output.add_raw(std::move(text));
    };
    for (const auto& declaration : program.declarations) {
        emit_in_regions(declaration, render_type_declarations(render_type_declarations, declaration,
                                                              type_stage::early));
    }
    ir_detail::visit_declarations(program.declarations, [&](const ir_declaration& declaration) {
        if (!is_type(declaration) && !is_concept(declaration)) return;
        auto names = signature_names(declaration);
        if (is_concept(declaration)) {
            names.merge(names_in(render_declaration(declaration, expression_options)));
        }
        emit_early_named(names);
    });
    // So is every type alias that can be, as the types it names are declared
    // there, so that it is ordered like a type.
    {
        auto aliases = std::vector<const early_entry*>{};
        for (const auto& [name, entry] : early_candidates) {
            if (entry.declaration->kind == declaration_kind::type) aliases.push_back(&entry);
        }
        std::ranges::sort(aliases, {}, [&](const early_entry* entry) {
            return position(entry->declaration->span.begin);
        });
        for (const auto* entry : aliases) emit_early(emit_early, *entry);
    }
    // A concept that names a type alias or constant not defined early, or such
    // a concept, is defined in source order after it.
    {
        auto others = std::vector<std::pair<std::string, std::set<std::string>>>{};
        for (const auto& [concept_declaration, path] : concepts) {
            if (late_concepts.contains(concept_declaration->name)) continue;
            auto names = names_in(render_declaration(*concept_declaration, expression_options));
            if (std::ranges::any_of(names, [&](const auto& name) {
                    const auto [first, last] = early_candidates.equal_range(name);
                    return first != last && std::none_of(first, last, [&](const auto& entry) {
                        return early_objects.contains(entry.second.declaration);
                    });
                })) {
                late_concepts.insert(concept_declaration->name);
            }
            else {
                others.emplace_back(concept_declaration->name, std::move(names));
            }
        }
        add_dependent_concepts(late_concepts, others);
    }
    // A type whose template head, `requires` clause or template parameter
    // defaults name such an alias or constant is declared with its definition.
    ir_detail::visit_declarations(program.declarations, [&](const ir_declaration& declaration) {
        if (!is_type(declaration)) return;
        auto names = template_head_names(declaration);
        for (const auto& parameter : declaration.template_parameters) {
            add_type_names(parameter.default_type, names);
            add_identifiers(parameter.default_value.tree().tokens, names);
        }
        if (std::ranges::any_of(names, [&](const auto& name) {
                const auto [first, last] = early_candidates.equal_range(name);
                return first != last && std::none_of(first, last, [&](const auto& entry) {
                    return early_objects.contains(entry.second.declaration);
                });
            })) {
            heads_named_late.insert(&declaration);
        }
    });
    for (const auto& declaration : program.declarations) {
        emit_in_regions(declaration, render_type_declarations(render_type_declarations, declaration,
                                                              type_stage::defaults));
    }
    for (const auto& [concept_declaration, path] : concepts) {
        if (late_concepts.contains(concept_declaration->name)) continue;
        emit_concept(emit_concept, *concept_declaration, path);
    }
    for (const auto& declaration : program.declarations) {
        emit_in_regions(declaration, render_type_declarations(render_type_declarations, declaration,
                                                              type_stage::late));
    }
    leave_regions();

    // Interleave declarations with the Cpp1 lines around them: each declaration is
    // emitted where it begins, and the lines it spans are not copied.
    auto next_declaration = program.declarations.begin();
    auto covered_through = std::uint32_t{0};
    // The last source line copied, when nothing was emitted after it. A Cpp1
    // line that follows it is copied without a `#line`, which could split a
    // macro invocation or a block comment.
    auto copied_through = std::uint32_t{0};
    const auto copy_source_line = [&](std::size_t index) {
        const auto& line = source.lines()[index];
        const auto line_number = line_number_at(index);
        if (line_number <= covered_through || line.category == source_category::cpp2) return;
        leave_regions();
        if (line.category == source_category::raw_string || continues_line(source, index)) {
            output.add_verbatim_line(line_number, line.text);
            copied_through = line_number;
            return;
        }
        if (line.category == source_category::preprocessor ||
            line.category == source_category::import) {
            const auto header = whole_include_header(line.text);
            if (!header.empty() && output.has_include(header)) {
                copied_through = 0;
                return;
            }
        }
        const auto text = line.category == source_category::preprocessor
            ? lowering_detail::cpp1_include_line(line.text) : line.text;
        if (copied_through != 0 && copied_through + 1 == line_number) {
            output.add_verbatim_line(line_number, text);
        }
        else {
            output.add_raw("\n");
            emit_line(line_number, text);
        }
        copied_through = line_number;
    };
    // Whether the regions enclosing source line `line` include those of `base`.
    const auto in_base = [&](std::uint32_t line) {
        const auto& chain = chain_at(line);
        return chain.size() >= base->size() && std::equal(base->begin(), base->end(), chain.begin());
    };
    // A file-scope type that holds whole a type not yet defined, a later one
    // that did not move ahead of it or one waiting, waits until that type is
    // defined, in place or moved, when both are in the same regions, since it
    // cannot be defined before.
    struct waiting_holder final {
        const ir_declaration* declaration = nullptr;
        line_text text;
        // How many of the types it waits for are not yet defined.
        std::size_t awaited = 0;
    };
    auto waiting_holders = std::vector<waiting_holder>{};
    auto waiting_declarations = std::set<const ir_declaration*>{};
    // The waiting holder and awaited type that the definition of each type,
    // or of the file-scope declaration that holds it, defines.
    auto holder_waits = std::multimap<const ir_declaration*, std::pair<std::size_t, std::size_t>>{};
    auto awaited_defined = std::set<std::pair<std::size_t, std::size_t>>{};
    auto defined_types = std::set<const ir_declaration*>{};
    const auto awaited_types = [&](const ir_declaration& holder, const line_text& rendered) {
        auto result = std::vector<std::pair<const ir_declaration*, const ir_declaration*>>{};
        if (!is_type(holder) || !holder.alias.empty()) return result;
        const auto& entries = index_of(program.declarations);
        const auto own = own_names(holder, rendered);
        for (const auto& name : complete_names(holder)) {
            if (own.contains(name)) continue;
            for (auto [entry, last] = entries.objects.equal_range(name); entry != last; ++entry) {
                const auto* type = entry->second.object;
                const auto& path = entry->second.path;
                if (!is_type(*type) || !type->alias.empty() || moved_objects.contains(type) ||
                    defined_types.contains(type) ||
                    !may_name_in(rendered, name, path.empty() ? nullptr : path.back(), nullptr)) {
                    continue;
                }
                const auto* top = path.empty() ? type : path.front();
                if (!waiting_declarations.contains(top) &&
                    position(type->span.begin) < position(holder.span.begin)) {
                    continue;
                }
                if (chain_of(type->span.begin.line) != chain_of(holder.span.begin.line)) {
                    return decltype(result){};
                }
                result.emplace_back(type, top);
            }
        }
        return result;
    };
    const auto wait_for = [&](const ir_declaration& holder, line_text text,
        const std::vector<std::pair<const ir_declaration*, const ir_declaration*>>& awaited) {
        const auto index = waiting_holders.size();
        waiting_holders.push_back({&holder, std::move(text), awaited.size()});
        waiting_declarations.insert(&holder);
        for (std::size_t each = 0; each < awaited.size(); ++each) {
            holder_waits.emplace(awaited[each].first, std::pair{index, each});
            holder_waits.emplace(awaited[each].second, std::pair{index, each});
        }
    };
    // Records that `defined` is defined, and emits by `emit` each waiting
    // type that then waits for nothing, which is defined in turn.
    const auto define_type = [&](const ir_declaration& defined, const auto& emit) {
        for (auto pending = std::vector<const ir_declaration*>{&defined}; !pending.empty();) {
            const auto* value = pending.back();
            pending.pop_back();
            if (!defined_types.insert(value).second) continue;
            for (auto [entry, last] = holder_waits.equal_range(value); entry != last; ++entry) {
                auto& waiting = waiting_holders[entry->second.first];
                if (!awaited_defined.insert(entry->second).second || --waiting.awaited != 0) {
                    continue;
                }
                emit(*waiting.declaration, std::move(waiting.text));
                waiting_declarations.erase(waiting.declaration);
                pending.push_back(waiting.declaration);
            }
        }
    };
    // A namespace-scope object that a later Cpp1 line names is defined before
    // the first such line, and the lines without Cpp2 before it, with the
    // objects before it, in source order, so
    // that it is initialized before a Cpp1 object initialized from it; but
    // the first that names something defined later, or is in other regions,
    // and those after it, are defined with the others.
    struct object_path final {
        const ir_declaration* object = nullptr;
        std::vector<const ir_declaration*> path;
    };
    auto source_objects = std::vector<object_path>{};
    {
        auto pending = std::vector<object_path>{};
        const auto add = [&](const member_list& members, const object_path& from) {
            for (auto member = members.rbegin(); member != members.rend(); ++member) {
                if (is_namespace(*member)) {
                    auto inner = from;
                    inner.path.push_back(&*member);
                    pending.push_back(std::move(inner));
                }
                else if (is_deferred_object(*member) && !declared_at_definition.contains(&*member)) {
                    pending.push_back({&*member, from.path});
                }
            }
        };
        for (add(program.declarations, {}); !pending.empty();) {
            auto next = std::move(pending.back());
            pending.pop_back();
            if (next.object != nullptr) source_objects.push_back(std::move(next));
            else add(next.path.back()->members, next);
        }
    }
    // The first line of the lines without Cpp2 that hold each line, as the
    // lines of a Cpp1 class do.
    auto cpp1_run_start = std::vector<std::uint32_t>(source.lines().size() + 1);
    for (std::size_t index = 0; index < source.lines().size(); ++index) {
        const auto line = line_number_at(index);
        cpp1_run_start[line] = index > 0 && source.lines()[index - 1].category != source_category::cpp2
            ? cpp1_run_start[line - 1] : line;
    }
    // The line before which each must be defined.
    auto define_by = std::vector<std::uint32_t>(source_objects.size(), UINT32_MAX);
    for (auto each = source_objects.size(); each-- > 0;) {
        const auto& object = *source_objects[each].object;
        if (const auto word = cpp1_words.find(object.name); word != cpp1_words.end()) {
            const auto after = std::ranges::upper_bound(word->second, object.span.end.line);
            if (after != word->second.end()) define_by[each] = cpp1_run_start[*after];
        }
        if (each + 1 < define_by.size()) define_by[each] = std::min(define_by[each], define_by[each + 1]);
    }
    auto next_object = std::size_t{0};
    const auto define_objects_before = [&](std::uint32_t line) {
        for (; next_object < source_objects.size() && define_by[next_object] <= line; ++next_object) {
            const auto& [object, path] = source_objects[next_object];
            if (names_late(*object, {}, object) ||
                chain_at(object->span.begin.line) != chain_at(line)) {
                next_object = source_objects.size();
                return;
            }
            auto text = line_text{};
            for (const auto* space : path) text += namespace_head(space->name) + " { ";
            text.append(render_declaration(*object, expression_options));
            for (std::size_t level = 0; level < path.size(); ++level) text += " }";
            leave_regions();
            output.add_raw("\n");
            emit_line(object->span.begin.line, std::move(text), object->span.end.line);
            objects_in_place.insert(object);
            names_in_place.insert(object->name);
        }
    };
    for (auto index = top_index; index < tail_index; ++index) {
        const auto line_number = line_number_at(index);
        if (source.lines()[index].category != source_category::cpp2 &&
            line_number > covered_through) {
            define_objects_before(line_number);
        }
        if (next_declaration != program.declarations.end() &&
            next_declaration->span.begin.line <= line_number) {
            leave_regions();
            base = &chain_at(line_number);
        }
        for (; next_declaration != program.declarations.end() &&
               next_declaration->span.begin.line <= line_number;
             ++next_declaration) {
            copied_through = 0;
            auto rendered = moved_objects.contains(&*next_declaration) ? line_text{}
                : render_type_definitions(render_type_definitions, *next_declaration);
            if (!rendered.empty()) {
                static_cast<void>(move_named_objects(program.declarations,
                    static_cast<std::size_t>(next_declaration - program.declarations.begin()),
                    rendered, true,
                    [&](const ir_declaration& object) {
                        return render_type_definitions(render_type_definitions, object);
                    },
                    [&](const ir_declaration& object, line_text text) {
                        const auto emit = [&](const ir_declaration& value, line_text text) {
                            suspend_regions(value.span.begin.line);
                            enter_regions(value.span.begin.line);
                            emit_line(value.span.begin.line, std::move(text), value.span.end.line);
                        };
                        emit(object, std::move(text));
                        define_type(object, emit);
                    }));
                resume_regions();
                // A using-declaration waits for the functions it names, here
                // in its namespaces.
                for (auto pending = waiting_usings.begin(); pending != waiting_usings.end();) {
                    if (is_late_using(*pending->declaration, next_declaration->span.begin,
                                      is_namespace(*next_declaration) ? &*next_declaration
                                                                      : nullptr) ||
                        !in_base(pending->declaration->span.begin.line)) {
                        ++pending;
                        continue;
                    }
                    auto text = line_text{};
                    for (const auto* space : pending->path) text += namespace_head(space->name) + " { ";
                    text.append(std::move(pending->text));
                    for (std::size_t level = 0; level < pending->path.size(); ++level) text += " }";
                    enter_regions(pending->declaration->span.begin.line);
                    emit_line(pending->declaration->span.begin.line, std::move(text));
                    late_usings.erase(pending->declaration);
                    pending = waiting_usings.erase(pending);
                }
                if (is_late_using(*next_declaration)) {
                    late_usings.insert(&*next_declaration);
                    waiting_usings.push_back({&*next_declaration, {}, std::move(rendered)});
                }
                else if (!moved_objects.contains(&*next_declaration)) {
                    if (const auto awaited = awaited_types(*next_declaration, rendered);
                        !awaited.empty()) {
                        wait_for(*next_declaration, std::move(rendered), awaited);
                    }
                    else {
                        enter_regions(next_declaration->span.begin.line);
                        emit_line(next_declaration->span.begin.line, std::move(rendered),
                                  next_declaration->span.end.line);
                    }
                }
            }
            if (!waiting_declarations.contains(&*next_declaration)) {
                define_type(*next_declaration, [&](const ir_declaration& value, line_text text) {
                    enter_regions(value.span.begin.line);
                    emit_line(value.span.begin.line, std::move(text), value.span.end.line);
                });
            }
            covered_through = std::max(covered_through, next_declaration->span.end.line);
        }
        copy_source_line(index);
    }
    for (auto& waiting : waiting_holders) {
        if (!waiting_declarations.contains(waiting.declaration)) continue;
        enter_regions(waiting.declaration->span.begin.line);
        emit_line(waiting.declaration->span.begin.line, std::move(waiting.text),
                  waiting.declaration->span.end.line);
    }
    leave_regions();
    // The regions at the end of the copied lines, where a push region that
    // encloses all code may be at a later point than at its first code line.
    base = &chain_at(static_cast<std::uint32_t>(tail_index + 1));

    const auto emit_chunks = [&](std::vector<line_chunk> chunks) {
        for (auto& chunk : chunks) {
            if (chunk.text.empty()) continue;
            output.add_raw("\n");
            enter_regions(chunk.line);
            emit_line(chunk.line, std::move(chunk.text), chunk.end_line);
        }
    };
    const auto emit_selected = [&](const auto& select) {
        for (const auto& declaration : program.declarations) {
            auto chunks = std::vector<line_chunk>{};
            render_selected(render_selected, declaration, select, chunks);
            emit_chunks(std::move(chunks));
        }
    };
    // The definitions in source order, except that one naming a function
    // whose return type is deduced, or a constexpr function, defined later,
    // waits until after it, since Cpp1 cannot call the one, or evaluate the
    // other, before its definition. A definition that waits is emitted at
    // file scope, in its namespaces.
    {
        auto definitions = std::vector<line_chunk>{};
        auto paths = std::vector<std::vector<const ir_declaration*>>{};
        auto path = std::vector<const ir_declaration*>{};
        for (const auto& declaration : program.declarations) {
            const auto first = definitions.size();
            render_function_definitions(render_function_definitions, declaration, definitions);
            for (auto index = first; index < definitions.size(); ++index) {
                const auto* defined = definitions[index].declaration;
                if (definitions[index].closes) path.pop_back();
                paths.push_back(path);
                if (defined != nullptr && is_namespace(*defined)) path.push_back(defined);
            }
        }
        // Whether a chunk defines a function or object, rather than opening or
        // closing a namespace or defining a lazy member.
        const auto defines_entity = [&](std::size_t index) {
            const auto* defined = definitions[index].declaration;
            return defined != nullptr && !is_namespace(*defined);
        };
        auto deduced = std::multimap<std::string, std::size_t>{};
        for (std::size_t index = 0; index < definitions.size(); ++index) {
            if (const auto* declaration = definitions[index].declaration;
                defines_entity(index) && declaration->kind == declaration_kind::function &&
                (deduces_result_type(*declaration) || declaration->is_constexpr ||
                 declared_at_definition.contains(declaration))) {
                deduced.emplace(declaration->name, index);
                // A constructor is also named by its type.
                if (const auto found = constructed_types.find(declaration);
                    found != constructed_types.end()) {
                    deduced.emplace(found->second->name, index);
                }
            }
        }
        auto emitted = std::vector<bool>(definitions.size(), false);
        // Objects keep their order, which is their order of initialization.
        // Constants are constant-initialized, so they are found by name, as is
        // an object first declared at its definition.
        auto objects = std::vector<std::size_t>{};
        auto constants = std::multimap<std::string, std::size_t>{};
        // A using-declaration that waited for the functions it names, by the
        // name it declares, which a definition before it may use.
        auto usings = std::multimap<std::string, std::size_t>{};
        for (std::size_t index = 0; index < definitions.size(); ++index) {
            if (!defines_entity(index)) continue;
            const auto& defined = *definitions[index].declaration;
            if (defined.kind == declaration_kind::using_declaration) {
                usings.emplace(using_declared_name(defined), index);
            }
            if (defined.kind != declaration_kind::object) continue;
            if (defined.alias.empty()) objects.push_back(index);
            if (!defined.alias.empty() || declared_at_definition.contains(&defined)) {
                constants.emplace(defined.name, index);
            }
        }
        const auto names_non_function = [&](const token& value) {
            const auto found = referenced.find(at(value.span.begin));
            if (found == referenced.end()) return false;
            const auto* named = find_symbol(input, found->second);
            return named != nullptr && named->kind != declaration_kind::function;
        };
        // The names in each definition's text and in its source, which holds
        // its function expressions, except a name that every use in the
        // source finds declared as something other than a function, such as
        // a local, and its own name unless its source uses it.
        auto names_of = std::vector<std::set<std::string>>(definitions.size());
        // The names in the default template arguments of each type template.
        auto default_names = std::multimap<std::string, std::set<std::string>>{};
        ir_detail::visit_declarations(program.declarations, [&](const ir_declaration& value) {
            if (!is_type(value)) return;
            auto names = std::set<std::string>{};
            for (const auto& parameter : value.template_parameters) {
                add_type_names(parameter.default_type, names);
                add_identifiers(parameter.default_value.tree().tokens, names);
            }
            if (!names.empty()) default_names.emplace(value.name, std::move(names));
        });
        // The names in each definition's text, which name the constants it uses.
        auto text_names_of = std::vector<std::set<std::string>>(definitions.size());
        // The names each definition's source uses only as members, `x.f()`.
        auto member_names_of = std::vector<std::set<std::string>>(definitions.size());
        const auto follows_dot = [&](const token& value) {
            const auto found = std::lower_bound(source_tokens.begin(), source_tokens.end(),
                at(value.span.begin),
                [&](const auto* item, const auto& position) { return at(item->span.begin) < position; });
            return found != source_tokens.begin() && (*std::prev(found))->text == ".";
        };
        for (std::size_t index = 0; index < definitions.size(); ++index) {
            if (!defines_entity(index)) continue;
            auto& names = names_of[index];
            names = names_in(definitions[index].text);
            text_names_of[index] = names;
            auto other_uses = std::set<std::string>{};
            auto function_uses = std::set<std::string>{};
            auto free_uses = std::set<std::string>{};
            const auto& span = definitions[index].declaration->span;
            auto first = std::lower_bound(identifiers.begin(), identifiers.end(), at(span.begin),
                [&](const auto* value, const auto& position) { return at(value->span.begin) < position; });
            for (; first != identifiers.end() &&
                   at((*first)->span.begin) <= source_end(*definitions[index].declaration);
                 ++first) {
                if (at((*first)->span.begin) == at(span.begin)) continue;
                const auto& text = (*first)->text;
                auto name = text.substr(text.rfind("::") == std::string::npos ? 0 : text.rfind("::") + 2);
                if (name.size() == text.size() && names_non_function(**first)) other_uses.insert(name);
                else function_uses.insert(name);
                if (name.size() == text.size() && follows_dot(**first)) {
                    member_names_of[index].insert(name);
                }
                else {
                    free_uses.insert(name);
                }
                names.insert(std::move(name));
            }
            for (const auto& name : free_uses) member_names_of[index].erase(name);
            for (const auto& name : other_uses) {
                if (!function_uses.contains(name)) names.erase(name);
            }
            if (const auto& own = definitions[index].declaration->name; !function_uses.contains(own)) {
                names.erase(own);
            }
            // A type template it names may use its default template arguments.
            auto defaults = std::set<std::string>{};
            for (const auto& name : text_names_of[index]) {
                for (auto [entry, last] = default_names.equal_range(name); entry != last; ++entry) {
                    defaults.insert(entry->second.begin(), entry->second.end());
                }
            }
            names.insert(defaults.begin(), defaults.end());
            text_names_of[index].merge(defaults);
        }
        auto operators_of = std::vector<std::set<std::string>>(definitions.size());
        for (std::size_t index = 0; index < definitions.size(); ++index) {
            if (defines_entity(index)) {
                operators_of[index] = called_operators(*definitions[index].declaration);
            }
        }
        // Whether definition `index` waits for `other`, not yet emitted: an
        // object for the earlier objects, and any definition for a constant
        // it names and for a deduced function it may call, its own other
        // overloads included.
        const auto waits_for = [&](std::size_t index, std::size_t other) {
            if (other == index || emitted[other]) return false;
            const auto& defined = *definitions[other].declaration;
            if (defined.kind == declaration_kind::object) {
                const auto innermost = [&](std::size_t chunk) {
                    return paths[chunk].empty() ? nullptr : paths[chunk].back();
                };
                if ((!defined.alias.empty() || declared_at_definition.contains(&defined)) &&
                    text_names_of[index].contains(defined.name) &&
                    (defined.scope == declaration_scope::type_scope ||
                     may_name_in(definitions[index].text, defined.name, innermost(other),
                                 innermost(index)))) {
                    return true;
                }
                const auto& waiting = *definitions[index].declaration;
                return defined.alias.empty() && waiting.kind == declaration_kind::object &&
                    waiting.alias.empty() && other < index;
            }
            if (defined.kind == declaration_kind::using_declaration) {
                return names_of[index].contains(using_declared_name(defined));
            }
            // A constant waits for the constructors of a type it names, also
            // through an alias.
            return names_of[index].contains(defined.name) ||
                operators_of[index].contains(defined.name) ||
                (constructed_types.contains(&defined) &&
                 definitions[index].declaration->kind == declaration_kind::object &&
                 std::ranges::any_of(named_with_aliases(*constructed_types.at(&defined)),
                     [&](const ir_declaration* type) {
                         return text_names_of[index].contains(type->name);
                     }));
        };
        // The constants and deduced functions not yet emitted that each
        // definition waits for, counted, and the definitions that wait for each.
        auto waited_count = std::vector<std::size_t>(definitions.size());
        auto waiters = std::vector<std::vector<std::size_t>>(definitions.size());
        for (std::size_t index = 0; index < definitions.size(); ++index) {
            if (!defines_entity(index)) continue;
            auto waited = std::set<std::size_t>{};
            const auto wait = [&](const auto& found, const std::set<std::string>& names) {
                for (const auto& name : names) {
                    for (auto [entry, last] = found.equal_range(name); entry != last; ++entry) {
                        if (waits_for(index, entry->second)) waited.insert(entry->second);
                    }
                }
            };
            wait(constants, text_names_of[index]);
            wait(usings, names_of[index]);
            wait(deduced, names_of[index]);
            // A constant names a type whose constructors it calls.
            wait(deduced, text_names_of[index]);
            // Also through an alias it names, `V: type == V_t;`.
            auto aliased_names = std::set<std::string>{};
            for (auto next = std::vector<std::string>(text_names_of[index].begin(),
                                                      text_names_of[index].end());
                 !next.empty();) {
                const auto name = std::move(next.back());
                next.pop_back();
                for (auto [entry, last] = type_aliases.equal_range(name); entry != last; ++entry) {
                    auto found = std::set<std::string>{};
                    add_identifiers(parse_expression_text(entry->second->alias).tokens, found);
                    for (const auto& other : found) {
                        if (aliased_names.insert(other).second) next.push_back(other);
                    }
                }
            }
            wait(deduced, aliased_names);
            wait(deduced, operators_of[index]);
            waited_count[index] = waited.size();
            for (const auto other : waited) waiters[other].push_back(index);
        }
        // Whether each definition is an object that keeps its order.
        auto ordered = std::vector<bool>(definitions.size(), false);
        for (const auto index : objects) ordered[index] = true;
        // The first ordered object not yet emitted, which the later ones wait for.
        auto next_object = std::size_t{0};
        const auto ready = [&](std::size_t index) {
            return waited_count[index] == 0 && (!ordered[index] || objects[next_object] == index);
        };
        auto waiting = std::set<std::size_t>{};
        // The waiting definitions that are ready.
        auto ready_waiting = std::set<std::size_t>{};
        const auto mark_emitted = [&](std::size_t index) {
            emitted[index] = true;
            waiting.erase(index);
            ready_waiting.erase(index);
            const auto now_ready = [&](std::size_t other) {
                if (waiting.contains(other) && ready(other)) ready_waiting.insert(other);
            };
            for (const auto other : waiters[index]) {
                if (--waited_count[other] == 0) now_ready(other);
            }
            while (next_object < objects.size() && emitted[objects[next_object]]) ++next_object;
            if (next_object < objects.size()) now_ready(objects[next_object]);
        };
        const auto emit_definition = [&](std::size_t index) {
            auto& chunk = definitions[index];
            auto wrapped = line_text{};
            for (const auto* space : paths[index]) wrapped += namespace_head(space->name) + " { ";
            wrapped.append(std::move(chunk.text));
            for (std::size_t level = 0; level < paths[index].size(); ++level) wrapped += " }";
            output.add_raw("\n");
            enter_regions(chunk.line);
            emit_line(chunk.line, std::move(wrapped), chunk.end_line);
            mark_emitted(index);
        };
        // Emits the waiting definitions that are ready, in passes over them in
        // source order, after `forced` when no ready one precedes it.
        const auto emit_waiting = [&](std::optional<std::size_t> forced) {
            auto last = std::optional<std::size_t>{};
            if (forced && (ready_waiting.empty() || *forced <= *ready_waiting.begin())) {
                emit_definition(*forced);
                last = forced;
            }
            while (!ready_waiting.empty()) {
                // The next ready one in this pass, else the first in the next.
                auto next = last ? ready_waiting.upper_bound(*last) : ready_waiting.begin();
                if (next == ready_waiting.end()) next = ready_waiting.begin();
                last = *next;
                emit_definition(*next);
            }
        };
        auto depth = std::size_t{0};
        for (std::size_t index = 0; index < definitions.size(); ++index) {
            auto& chunk = definitions[index];
            if (chunk.closes) --depth;
            else if (!defines_entity(index)) {
                if (chunk.declaration != nullptr) ++depth;
            }
            else if (!ready(index)) {
                waiting.insert(index);
                continue;
            }
            else {
                mark_emitted(index);
            }
            if (!chunk.text.empty()) {
                output.add_raw("\n");
                enter_regions(chunk.line);
                emit_line(chunk.line, std::move(chunk.text), chunk.end_line);
            }
            if (depth == 0) emit_waiting(std::nullopt);
        }
        // Definitions that wait for each other, as through a name that only
        // seems to call a function, follow in source order, each with those
        // that wait only for it, a cycle that waits for no other first, and in
        // it first one whose calls need only declarations: member calls,
        // `x.f()`, which may call a member rather than `f`, and calls of a
        // function whose result type is declared.
        const auto waits_only_for_declarations = [&](std::size_t index) {
            return std::ranges::all_of(waiting, [&](std::size_t other) {
                const auto& defined = *definitions[other].declaration;
                return !waits_for(index, other) || (defined.kind == declaration_kind::function &&
                    (member_names_of[index].contains(defined.name) ||
                     !deduces_result_type(defined)) &&
                    !operators_of[index].contains(defined.name));
            });
        };
        // The waiting definitions each waits for.
        auto waited_by = std::vector<std::vector<std::size_t>>(definitions.size());
        for (const auto index : waiting) {
            for (const auto other : waiting) {
                if (waits_for(index, other)) waited_by[index].push_back(other);
            }
        }
        constexpr auto none = std::numeric_limits<std::size_t>::max();
        while (!waiting.empty()) {
            // The cycles of waiting definitions, as the strongly connected
            // components of the definitions they wait for, and whether each
            // waits for a definition outside it.
            auto component = std::vector<std::size_t>(definitions.size(), none);
            auto component_size = std::vector<std::size_t>{};
            auto waits_outside = std::vector<bool>{};
            {
                auto order = std::vector<std::size_t>(definitions.size(), none);
                auto low = std::vector<std::size_t>(definitions.size(), none);
                auto count = std::size_t{0};
                auto stack = std::vector<std::size_t>{};
                const auto visit = [&](const auto& self, std::size_t index) -> void {
                    const auto level = ordering_level{*definitions[index].declaration};
                    order[index] = low[index] = count++;
                    stack.push_back(index);
                    for (const auto other : waited_by[index]) {
                        if (emitted[other]) continue;
                        if (order[other] == none) {
                            self(self, other);
                            low[index] = std::min(low[index], low[other]);
                        }
                        else if (component[other] == none) {
                            low[index] = std::min(low[index], order[other]);
                        }
                    }
                    if (low[index] != order[index]) return;
                    const auto id = component_size.size();
                    component_size.push_back(0);
                    waits_outside.push_back(false);
                    for (auto member = none; member != index;) {
                        member = stack.back();
                        stack.pop_back();
                        component[member] = id;
                        ++component_size[id];
                    }
                };
                for (const auto index : waiting) {
                    if (order[index] == none) visit(visit, index);
                }
                for (const auto index : waiting) {
                    for (const auto other : waited_by[index]) {
                        if (!emitted[other] && component[other] != component[index]) {
                            waits_outside[component[index]] = true;
                        }
                    }
                }
            }
            // Whether a waiting definition waits for itself through others.
            const auto in_cycle = [&](std::size_t index) {
                return component_size[component[index]] > 1;
            };
            // Whether it is in a cycle that waits for nothing outside it.
            const auto in_last_cycle = [&](std::size_t index) {
                return in_cycle(index) && !waits_outside[component[index]];
            };
            auto first = std::ranges::find_if(waiting, [&](std::size_t index) {
                return in_last_cycle(index) && waits_only_for_declarations(index);
            });
            if (first == waiting.end()) first = std::ranges::find_if(waiting, in_last_cycle);
            if (first == waiting.end()) first = std::ranges::find_if(waiting, in_cycle);
            emit_waiting(first == waiting.end() ? *waiting.begin() : *first);
        }
    }
    emit_selected([](const ir_declaration& declaration) {
        return line_text{declaration.trailing_cpp1};
    });
    leave_regions();
    copied_through = 0;
    for (auto index = tail_index; index < source.lines().size(); ++index) copy_source_line(index);

    if (!options.header_guard.empty() && (source.has_cpp2() || all_std)) {
        output.add_raw("\n#endif\n");
    }
    auto text = substitute_function_expressions(output.take(), render_lambda);
    const auto add_runtime_header = [&](std::string_view header) {
        const auto runtime = std::ranges::find_if(text.pieces(), [](const auto& piece) {
            return piece.text.find("#include \"cpp2util.h\"\n") != std::string::npos;
        });
        if (runtime != text.pieces().end()) add_runtime_include(runtime->text, header);
    };
    if (options.experiments.enabled("checked-arithmetic") &&
        std::any_of(text.pieces().begin(), text.pieces().end(), [](const auto& piece) {
            return piece.text.find("cpp2::checked_") != std::string::npos ||
                piece.text.find("cpp2::wrapping_") != std::string::npos ||
                piece.text.find("arithmetic_safety") != std::string::npos;
        })) {
        add_runtime_header("cpp2checked.h");
    }
    if (options.experiments.enabled("comprehension") &&
        std::any_of(text.pieces().begin(), text.pieces().end(), [](const auto& piece) {
            return piece.text.find("cpp2::comprehend") != std::string::npos;
        })) {
        add_runtime_header("cpp2comprehension.h");
    }
    if (try_hoists.count > 0) add_runtime_header("cpp2try.h");
    auto emitted = output.finish(text, options.line_directives);
    return {std::move(emitted.text), std::move(emitted.source_map)};
}

}

auto emit_cpp1(const ir_program& input, const scope_model& scopes, const source_text& source,
               const token_list& tokens, const translation_options& options,
               const initialization_plan& plan) -> emit_result {
    try {
        return emit_program(input, scopes, source, tokens, options, plan);
    }
    catch (const ordering_too_deep& error) {
        auto result = emit_result{};
        result.error = diagnostic{"nesting-too-deep", diagnostic_severity::error, error.span,
            "'" + error.first + "' names declarations that must be defined ahead of it, "
            "each named by the one before, more than " + std::to_string(max_nesting_depth) +
            " levels deep"};
        return result;
    }
}

}
