#include "ordering.hpp"

#include "../metafunction_names.hpp"
#include "distinct_types.hpp"
#include "generated_text.hpp"
#include "special_members.hpp"
#include "type_lookup.hpp"
#include "type_rules.hpp"

#include <algorithm>
#include <map>
#include <memory>
#include <optional>
#include <ranges>
#include <set>
#include <string>
#include <utility>

namespace cppfrontier::reflection_detail {

namespace {

constexpr auto union_memberwise_code = "union-memberwise";

// The type of the parameter after `this` of `member`, without a top-level
// `const`, as `copy o: const T` takes a `T`.
auto compared_type(const ir_declaration& member) -> const type_id& {
    const auto* type = &member.parameters[1].type;
    while (type->kind == type_kind::constant && !type->children.empty()) {
        type = &type->children.front();
    }
    return *type;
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
    const auto has = [&](std::string_view name) { return has_metafunction(*declared, name); };
    auto result = has(metafunction_name::partially_ordered) || has(metafunction_name::partially_ordered_value);
    // An alias, `real: type == double;`, is the type it names.
    if (!declared->alias.empty()) {
        result = is_partially_ordered(program, inner_scope, declared_parent,
                                      parse_type(declared->alias.source()), known, &parameters);
    }
    else if (!result && (has(metafunction_name::ordered) || has(metafunction_name::weakly_ordered) ||
                         has(metafunction_name::value) || has(metafunction_name::weakly_ordered_value))) {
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
auto apply_ordered(metafunction_context& context) -> void {
    auto& program = context.state.program;
    auto& declaration = context.type;
    const auto* parent = context.parent;
    const auto name = context.name;
    auto& partially_ordered = context.state.partially_ordered;
    const auto& experiments = context.state.experiments;
    auto& diagnostics = context.state.diagnostics;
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
    if (has_metafunction(declaration, metafunction_name::union_type)) {
        diagnostics.push_back({union_memberwise_code, diagnostic_severity::error, declaration.span,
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
            const auto partial = name.ends_with(metafunction_name::value) ? "@partially_ordered_value"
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

}

auto ordering_of(std::string_view metaclass) -> std::string_view {
    if (metaclass == metafunction_name::ordered || metaclass == metafunction_name::value) return "strong_ordering";
    if (metaclass == metafunction_name::weakly_ordered || metaclass == metafunction_name::weakly_ordered_value) {
        return "weak_ordering";
    }
    if (metaclass == metafunction_name::partially_ordered || metaclass == metafunction_name::partially_ordered_value) {
        return "partial_ordering";
    }
    return {};
}

auto compares_with_that(const ir_program& program, const ir_declaration& type,
                        const ir_declaration* parent, const ir_declaration& member) -> bool {
    return member.kind == declaration_kind::function && member.parameters.size() == 2 &&
        (that_parameter(member) != nullptr ||
         names_own_type(program, type, parent, compared_type(member)));
}

auto apply_hashable(metafunction_context& context) -> void {
    if (precedes_distinct_type(context)) return;
    auto& program = context.state.program;
    auto& declaration = context.type;
    const auto& aliases = context.state.aliases;
    auto& diagnostics = context.state.diagnostics;
    // Its alternatives share storage, which a memberwise hash cannot read.
    if (has_metafunction(declaration, metafunction_name::union_type)) {
        diagnostics.push_back({
            union_memberwise_code, diagnostic_severity::error, declaration.span,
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
        added->as<statement::expression_form>().text = parsed_expression{std::move(text), {}};
    };
    auto result = std::make_unique<statement>(statement_kind::declaration_statement);
    result->span = declaration.span;
    auto& ret = result->as<statement::declaration_form>().declaration.emplace();
    ret.name = "ret";
    ret.type = parse_type("std::size_t");
    ret.initializer = parsed_expression{"0", {}};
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
        declaration.printed->generated.push_back(
            {printed + "}", std::nullopt, {declaration.members.back().symbol}});
    }
}

auto apply_ordered_value(metafunction_context& context) -> void {
    apply_ordered(context);
    if (context.name.ends_with(metafunction_name::value)) {
        apply_basic_value(context);
    }
}

}
