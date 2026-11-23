#include "capture_changes.hpp"

#include <algorithm>
#include <string>
#include <type_traits>
#include <variant>

#include "ir_walk.hpp"
#include "mentions.hpp"

namespace cppfrontier {
namespace {

// How an expression's value is used: read, or perhaps changed. A whole
// argument of `call` is changed unless every candidate takes it `in` or `copy`.
struct use final {
    bool changed = false;
    const expression* call = nullptr;
    std::size_t argument = 0;
    bool spread = false;
};

constexpr auto read = use{};
constexpr auto changed = use{true};

auto keeps_value(passing_style passing) -> bool {
    return passing == passing_style::in || passing == passing_style::in_ref ||
        passing == passing_style::copy;
}

// Whether an object of `type` initialized from a capture holds a copy of it:
// a deduced, fundamental or pointer type, or a type parameter of `templates`,
// which the capture's type deduces. Any other type, such as
// `std::span<int>`, may refer to the capture and need it not to be `const`.
auto copies_value(const type_id& type, const std::vector<template_parameter>& templates = {})
    -> bool {
    const auto* core = &type;
    while (core->kind == type_kind::constant && !core->children.empty()) {
        core = &core->children.front();
    }
    switch (core->kind) {
    case type_kind::none:
    case type_kind::deduced:
    case type_kind::fundamental:
    case type_kind::pointer:
        return true;
    case type_kind::name:
        return !core->is_global && core->components.size() == 1 &&
            !core->components.front().has_arguments &&
            std::ranges::any_of(templates, [&](const template_parameter& parameter) {
                return parameter.type.kind == type_kind::none && !parameter.is_variadic &&
                    parameter.name == core->components.front().identifier;
            });
    default:
        return false;
    }
}

// Finds whether a function expression's body may change one of its captures,
// `_0` for `x$`: a capture, or a postfix chain from it through members and
// dereferences such as `x$.m` or `x$*`, may change when it is assigned,
// incremented, has its address taken, is called, subscripted or iterated, has
// a member function called on it, is passed to a parameter not known to be
// `in` or `copy` of a type that copies it, initializes an object of a type
// that may refer to it, or is used where the rule does not know it is only
// read.
class capture_change_finder final {
public:
    capture_change_finder(const function_expression& expression, const known_types& types,
                          const std::vector<function_expression>& expressions)
        : types_{types}, expressions_{expressions} {
        for (const auto& capture : expression.captures) captures_.push_back(capture.name);
    }

    [[nodiscard]] auto changes(const ir_declaration& declaration) -> bool {
        const auto& scopes = types_.scopes();
        point_ = scopes.inside(declaration.symbol);
        declaration_type_ = declaration.type;
        for (const auto& contract : declaration.contracts) {
            check_contract(contract);
            for (const auto& capture : contract.captures) text(capture.expression, read);
        }
        for (const auto& value : declaration.named_returns) {
            text(value.initializer, copies_value(value.value.type) ? read : changed);
        }
        const auto form = return_form_of(declaration);
        if (!declaration.function_statements) {
            returned(declaration.body, form);
            return changed_;
        }
        ir_detail::visit_statements(declaration.function_statements->statements,
            [&](const statement& value) {
                if (!changed_) check(value, form);
            });
        return changed_;
    }

private:
    const known_types& types_;
    const std::vector<function_expression>& expressions_;
    std::vector<std::string> captures_;
    scope_point point_;
    type_id declaration_type_;
    bool changed_ = false;

    auto is_capture(const std::string& name) const -> bool {
        return std::find(captures_.begin(), captures_.end(), name) != captures_.end();
    }

    auto check_contract(const contract_clause& clause) -> void {
        for (const auto& flag : clause.flags) text(flag, read);
        if (!clause.group.empty()) text(parsed_expression{clause.group}, read);
        text(clause.condition, read);
        text(clause.message, read);
    }

    // A returned value is read, unless the function may return a reference
    // to it: a `forward` return of any chain, and a `decltype(auto)` one of
    // any chain but a capture's name.
    auto returned(const parsed_expression& value, return_form form) -> void {
        if (form == return_form::deduced_forwarding_ref ||
            form == return_form::declared_forwarding) {
            text(value, changed);
            return;
        }
        if (form == return_form::declared) {
            text(value, copies_value(declaration_type_) ? read : changed);
            return;
        }
        if (form != return_form::implicit_deduced && form != return_form::deduced_forwarding) {
            text(value, read);
            return;
        }
        const auto* whole = whole_expression(value.tree());
        const auto name = whole != nullptr && is_single_name(*whole) &&
            is_capture(value.tree().tokens[whole->first].text);
        text(value, name ? read : changed);
    }

    auto check(const statement& value, return_form form) -> void {
        const auto& scopes = types_.scopes();
        point_ = scopes.at(value);
        std::visit([&](const auto& part) {
            using part_type = std::remove_cvref_t<decltype(part)>;
            if constexpr (std::is_same_v<part_type, statement::expression_form>) {
                if (value.kind == statement_kind::return_statement) returned(part.text, form);
                else text(part.text, read);
            }
            else if constexpr (std::is_same_v<part_type, statement::declaration_form>) {
                // An initializer copies its value into an object of a type that copies it.
                const auto initialized = part.declaration && !part.declaration->initializer.empty();
                text(initialized ? part.declaration->initializer : part.text,
                     !initialized || copies_value(part.declaration->type) ? read : changed);
            }
            else if constexpr (std::is_same_v<part_type, statement::destructuring_form>) {
                text(part.initializer, changed);
            }
            else if constexpr (std::is_same_v<part_type, statement::block_form>) {
                for (const auto& parameter : part.parameters) {
                    point_ = scopes.at(parameter);
                    text(parameter.initializer,
                         keeps_value(parameter.value.passing) &&
                                 copies_value(parameter.value.type)
                             ? read : changed);
                }
            }
            else if constexpr (std::is_same_v<part_type, statement::if_form>) {
                text(part.condition, read);
            }
            else if constexpr (std::is_same_v<part_type, statement::loop_form>) {
                // A range-for calls its range's `begin` and `end`.
                text(part.condition, part.range_parameter ? changed : read);
                text(part.next, read);
            }
            else if constexpr (std::is_same_v<part_type, statement::contract_form>) {
                check_contract(part);
            }
        }, value.form);
    }

    auto text(const parsed_expression& value, use how) -> void {
        if (!changed_ && !value.empty()) walk(value.tree(), value.tree().root, how);
    }

    // Token `token` is used as `how`: a capture, or a function expression
    // whose captures copy their values where it appears, or a string literal
    // whose interpolations read theirs.
    auto mentioned(const expression_text& text, std::size_t token, use how) -> void {
        const auto& value = text.tokens[token];
        if (value.kind == expression_token_kind::string) {
            for (const auto& nested : interpolated_expressions(value.text)) {
                const auto parsed = parse_expression_text(nested);
                walk(parsed, parsed.root, read);
            }
            return;
        }
        if (const auto* nested = find_function_expression(expressions_, value.text)) {
            for (const auto& capture : nested->captures) {
                walk(capture.expression.tree(), capture.expression.tree().root, read);
            }
            return;
        }
        if (!is_capture(value.text)) return;
        if (how.call != nullptr) {
            const auto candidates = types_.callees(text, *how.call, point_);
            how.changed = candidates.unseen_function || candidates.functions.empty() ||
                !std::ranges::all_of(candidates.functions, [&](const ir_declaration* function) {
                    const auto* found = candidates.parameter_for(*function, how.argument);
                    return found != nullptr && keeps_value(found->passing) &&
                        (found->is_variadic || !how.spread) &&
                        copies_value(found->type, function->template_parameters);
                });
        }
        changed_ = changed_ || how.changed;
    }

    // A name that is not part of a parsed expression is changed.
    auto unparsed(const expression_text& text, const expression& node) -> void {
        auto token = node.first;
        for (const auto& child : node.children) {
            for (; token < child.first; ++token) mentioned(text, token, changed);
            token = child.last;
        }
        for (; token < node.last; ++token) mentioned(text, token, changed);
    }

    auto walk(const expression_text& text, const expression& node, use how) -> void {
        if (changed_) return;
        const auto& tokens = text.tokens;
        const auto children = [&](use each, std::size_t from = 0) {
            for (auto index = from; index < node.children.size(); ++index) {
                walk(text, node.children[index], each);
            }
        };
        switch (node.kind) {
        case expression_kind::name:
            if (is_single_name(node)) mentioned(text, node.first, how);
            return;
        case expression_kind::literal:
            for (auto index = node.first; index < node.last; ++index) mentioned(text, index, read);
            return;
        case expression_kind::group:
            if (node.children.size() == 1) walk(text, node.children.front(), how);
            else children(read);
            return;
        case expression_kind::member:
            // A member of a capture is part of it.
            walk(text, node.children[0], how);
            return;
        case expression_kind::call: {
            if (tokens[node.op].text != "(") {
                children(changed);
                return;
            }
            const auto& callee = node.children.front();
            if (compile_time_child(text, node, 1)) return;
            // The receiver of a member call is its argument 0.
            if (callee.kind == expression_kind::member) {
                walk(text, callee, use{false, &node, 0});
            }
            else {
                walk(text, callee, changed);
            }
            for (auto index = std::size_t{1}; index < node.children.size(); ++index) {
                const auto& argument = node.children[index];
                const auto spread = argument.kind == expression_kind::postfix &&
                    tokens[argument.op].text == "...";
                walk(text, spread ? argument.children.front() : argument,
                     use{false, &node, index, spread});
            }
            return;
        }
        case expression_kind::subscript:
            walk(text, node.children.front(), changed);
            children(read, 1);
            return;
        case expression_kind::postfix: {
            const auto& op = tokens[node.op].text;
            walk(text, node.children.front(),
                 op == "*" || op == "..." ? how : op == "~" ? read : changed);
            return;
        }
        case expression_kind::prefix: {
            const auto reads = std::all_of(tokens.begin() + static_cast<std::ptrdiff_t>(node.first),
                tokens.begin() + static_cast<std::ptrdiff_t>(node.children.front().first),
                [](const expression_token& op) {
                    return op.text == "-" || op.text == "+" || op.text == "!" || op.text == "~";
                });
            walk(text, node.children.front(), reads ? read : changed);
            return;
        }
        case expression_kind::argument: {
            const auto& op = tokens[node.op].text;
            walk(text, node.children.front(), op == "copy" || op == "in" ? read : changed);
            return;
        }
        case expression_kind::binary: {
            // A stream `s << x` is changed, and so is the target of `s >> x`.
            const auto first = node.children.size() > 1 ? binary_operator(tokens, node, 1)
                                                        : std::string{};
            walk(text, node.children.front(), first == "<<" || first == ">>" ? changed : read);
            for (auto index = std::size_t{1}; index < node.children.size(); ++index) {
                walk(text, node.children[index],
                     binary_operator(tokens, node, index) == ">>" ? changed : read);
            }
            return;
        }
        case expression_kind::assignment: {
            // `v = x` initializes or assigns a `v` of its known type, which may refer to `x`.
            const auto& target = node.children[0];
            const auto type = tokens[node.op].text == "=" ? types_.type_of(text, target, point_)
                                                          : std::nullopt;
            walk(text, target, changed);
            walk(text, node.children[1], !type || copies_value(type->type) ? read : changed);
            return;
        }
        case expression_kind::typed_value:
            // `:T = x` initializes a `T`, which may refer to `x`.
            walk(text, node.children[1],
                 copies_value(parse_type(tokens, node.children[0].first, node.children[0].last))
                     ? read : changed);
            return;
        case expression_kind::is_as:
            // `x as T` is `x` or a `T` made from it, which may refer to it;
            // `x is (v)` evaluates the value `v`.
            if (tokens[node.op].text != "as") {
                children(read);
                return;
            }
            walk(text, node.children[0],
                 copies_value(parse_type(tokens, node.children[1].first, node.children[1].last))
                     ? how : changed);
            return;
        case expression_kind::conditional:
        case expression_kind::range:
            children(read);
            return;
        case expression_kind::inspect:
        case expression_kind::pattern_test: {
            // The subject may be bound by reference, and a value initializes
            // the inspect's result type, which may refer to it.
            walk(text, node.children.front(), changed);
            const auto values = node.kind != expression_kind::inspect ||
                    copies_value(parse_type(tokens, node.children[1].first,
                                            node.children[1].last))
                ? read : changed;
            for (auto index = std::size_t{1}; index < node.children.size(); ++index) {
                const auto& alternative = node.children[index];
                if (alternative.kind != expression_kind::alternative) continue;
                const auto parts = inspect_alternative_of(tokens, alternative);
                for (const auto* pattern : parts.patterns) walk(text, *pattern, read);
                if (parts.guard != nullptr) walk(text, *parts.guard, read);
                if (parts.value != nullptr) walk(text, *parts.value, values);
            }
            return;
        }
        case expression_kind::comprehension:
            walk(text, node.children.front(), changed);
            children(read, 2);
            return;
        case expression_kind::requires_expression:
        case expression_kind::parameter:
        case expression_kind::requirement:
            return;
        case expression_kind::sequence:
            unparsed(text, node);
            children(how);
            return;
        case expression_kind::fold:
        case expression_kind::alternative:
            children(changed);
            return;
        }
    }
};

}

auto unchanged_capture_lambdas(const ir_program& program, const known_types& types)
    -> std::set<symbol_id> {
    auto result = std::set<symbol_id>{};
    ir_detail::visit_declarations(program.declarations, [&](const ir_declaration& declaration) {
        if (!is_function_expression_name(declaration.name)) return;
        const auto* expression = find_function_expression(program.function_expressions,
                                                          declaration.name);
        if (expression == nullptr || expression->captures.empty()) return;
        if (!capture_change_finder{*expression, types, program.function_expressions}
                 .changes(declaration)) {
            result.insert(declaration.symbol);
        }
    });
    return result;
}

}
