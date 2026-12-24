#include "capture_changes.hpp"

#include <algorithm>
#include <string>
#include <string_view>
#include <type_traits>
#include <variant>

#include "expression_queries.hpp"
#include "interpolation.hpp"
#include "ir_walk.hpp"
#include "mentions.hpp"
#include "source_nodes.hpp"

namespace cppfrontier {
namespace {

// How an expression's value is used: read, perhaps changed, or written. A
// whole argument of `call` is changed unless every candidate takes it `in` or
// `copy`, and written when a candidate takes it `inout` or `out`. An
// `uncertain` read is one that only the type of the value tells from a
// change, as a call of a member on it.
struct use final {
    bool changed = false;
    const expression* call = nullptr;
    std::size_t argument = 0;
    bool spread = false;
    bool written = false;
    bool uncertain = false;
};

constexpr auto read = use{};
constexpr auto changed = use{true};
constexpr auto written = use{true, nullptr, 0, false, true};
constexpr auto uncertain = use{false, nullptr, 0, false, false, true};

// `how`, but uncertain.
auto uncertainly(use how) -> use {
    how.uncertain = true;
    return how;
}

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

// How the parameter `value` uses the value that initializes it: one
// that keeps it reads it if its type copies it, and any other writes it.
auto initializes(const parameter& value) -> use {
    return !keeps_value(value.passing) ? written
        : copies_value(value.type) ? read : changed;
}

// Finds whether a function expression's body may change one of its captures,
// `_0` for `x$`: a capture, or a postfix chain from it through members and
// dereferences such as `x$.m` or `x$*`, may change when it is assigned,
// incremented, has its address taken, is passed to a parameter not known to
// be `in` or `copy` of a type that copies it, initializes an object of a type
// that may refer to it, or is used where the rule does not know it is only
// read. A call of it or of a member on it that no Cpp2 function known to
// take it `in` may be, a subscript, a range `for` over it, and a dereference
// of a value of unknown type, write it as its type decides: with
// `assume_const`, they read it, and a compile tells (`assumed`); else they
// change it. A dereference of a pointer, a capture or a chain from one, reads
// it. A capture of a name the enclosing function sees as const changes
// only where it is written: assigned, incremented, has its address taken,
// passed or bound to a parameter `inout`, `out`, `move` or `forward`, or
// extracted into.
class capture_change_finder final {
public:
    capture_change_finder(const function_expression& expression, const known_types& types,
                          const std::vector<function_expression>& expressions, bool assume_const)
        : types_{types}, expressions_{expressions}, expression_{expression},
          assume_const_{assume_const} {
        for (const auto& capture : expression.captures) captures_.push_back(capture.name);
    }

    [[nodiscard]] auto changes(const ir_declaration& declaration) -> bool {
        const auto& scopes = types_.scopes();
        point_ = scopes.inside(declaration.symbol);
        outside_ = scopes.outside(declaration.symbol);
        declaration_type_ = declaration.type;
        for (const auto& capture : expression_.captures) {
            if (is_const_name(capture.expression.tree())) const_captures_.push_back(capture.name);
        }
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

    // Whether `changes` took an uncertain use of a capture to read it.
    [[nodiscard]] auto assumed() const -> bool { return assumed_; }

private:
    const known_types& types_;
    const std::vector<function_expression>& expressions_;
    const function_expression& expression_;
    bool assume_const_ = false;
    bool assumed_ = false;
    std::vector<std::string> captures_;
    std::vector<std::string> const_captures_;
    scope_point point_;
    scope_point outside_;
    type_id declaration_type_;
    bool changed_ = false;

    auto is_capture(const std::string& name) const -> bool {
        return std::find(captures_.begin(), captures_.end(), name) != captures_.end();
    }

    // Whether `value`, where the function expression appears, is a name or
    // a member chain `x.m` from one that is const there: an `in` parameter
    // or statement parameter, `this` or a member in a function with `in this`,
    // or an object declared `const` or `==`.
    auto is_const_name(const expression_text& value) const -> bool {
        const auto* node = whole_expression(value);
        while (node != nullptr && node->kind == expression_kind::member) {
            node = &node->children.front();
        }
        if (node == nullptr || !is_single_name(*node)) return false;
        const auto& scopes = types_.scopes();
        const auto* found = types_.name_at(value, node->first, outside_);
        if (found == nullptr) return false;
        if (const auto* owner = scopes.enclosing_type(found->point());
            found->kind == scope_model::entry_kind::object && owner != nullptr &&
            scopes.declared_in(*found, *owner) && !found->is_constant) {
            found = scopes.lookup("this", outside_);
            if (found == nullptr) return false;
        }
        if (found->declared_parameter != nullptr) {
            const auto passing = found->declared_parameter->passing;
            return passing == passing_style::in || passing == passing_style::in_ref;
        }
        return found->kind == scope_model::entry_kind::object &&
            (found->is_constant || found->type.kind == type_kind::constant);
    }

    // The capture named `name`, or null.
    auto capture_named(const std::string& name) const -> const function_expression::capture* {
        const auto found = std::ranges::find(expression_.captures, name,
                                             &function_expression::capture::name);
        return found == expression_.captures.end() ? nullptr : &*found;
    }

    // The type of what the capture `capture` copies, where its function expression appears.
    auto captured_type(const function_expression::capture& capture) const
        -> std::optional<known_type> {
        const auto* whole = whole_expression(capture.expression.tree());
        return whole != nullptr ? types_.type_of(capture.expression.tree(), *whole, outside_)
                                : std::nullopt;
    }

    // Whether `node` of `text` is a capture's name of type `type`, which
    // initializing a `type` copies.
    auto is_capture_of_type(const expression_text& text, const expression& node,
                            const type_id& type) const -> bool {
        const auto* capture = is_single_name(node) ? capture_named(text.tokens[node.first].text)
                                                   : nullptr;
        const auto captured = capture != nullptr ? captured_type(*capture) : std::nullopt;
        return captured && captured->type.text == type.text &&
            types_.declared_type(*captured) == types_.declared_type({type, point_});
    }

    // Whether `node` of `text`, possibly parenthesized, is a pointer, whose
    // dereference does not change it: a capture of an address, `x&$`, or a
    // value, as a capture or a chain from one, of pointer, `std::shared_ptr`
    // or `std::unique_ptr` type; none when its type is not known.
    auto is_pointer(const expression_text& text, const expression& node) const
        -> std::optional<bool> {
        const auto& value = ungrouped(text.tokens, node);
        const auto* capture = is_single_name(value) ? capture_named(text.tokens[value.first].text)
                                                    : nullptr;
        std::optional<known_type> type;
        if (capture != nullptr) {
            const auto& tree = capture->expression.tree();
            const auto* whole = whole_expression(tree);
            if (whole != nullptr && whole->kind == expression_kind::postfix &&
                tree.tokens[whole->op].text == "&") {
                return true;
            }
            type = captured_type(*capture);
        }
        else {
            type = types_.type_of(text, value, point_);
        }
        if (!type) return std::nullopt;
        const auto& core = type->type.core();
        return pointer_depth(type->type) > 0 ||
            (core.kind == type_kind::name && core.components.size() == 2 &&
             core.components[0].identifier == "std" &&
             (core.components[1].identifier == "shared_ptr" ||
              core.components[1].identifier == "unique_ptr"));
    }

    // Whether calling the capture `callee` leaves it unchanged: its type has a
    // `const` call operator, as a function pointer, a `std::function` or a
    // function expression without captures.
    auto is_const_callable(const expression_text& text, const expression& callee) const -> bool {
        const auto* capture = is_single_name(callee) ? capture_named(text.tokens[callee.first].text)
                                                     : nullptr;
        if (capture == nullptr) return false;
        if (const auto type = captured_type(*capture)) {
            const auto& core = type->type.core();
            if (pointer_depth(type->type) > 0 ||
                (core.kind == type_kind::name && core.components.size() == 2 &&
                 core.components[0].identifier == "std" &&
                 core.components[1].identifier == "function")) {
                return true;
            }
        }
        const auto& tree = capture->expression.tree();
        const auto* whole = whole_expression(tree);
        if (whole == nullptr || !is_single_name(*whole)) return false;
        const auto functions = types_.overloads(types_.name_at(tree, whole->first, outside_));
        const auto* function = functions.size() == 1
            ? find_function_expression(expressions_, functions.front()->name) : nullptr;
        return function != nullptr && function->captures.empty();
    }

    auto check_contract(const contract_clause& clause) -> void {
        for (const auto& flag : clause.flags) text(flag, read);
        text(clause.group, read);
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
        const auto* whole = whole_expression(value.tree());
        if (form == return_form::declared) {
            // A capture returned as its own type is copied.
            text(value, copies_value(declaration_type_) ||
                         (whole != nullptr &&
                          is_capture_of_type(value.tree(), *whole, declaration_type_))
                     ? read : changed);
            return;
        }
        if (form != return_form::implicit_deduced && form != return_form::deduced_forwarding) {
            text(value, read);
            return;
        }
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
                    text(parameter.initializer, initializes(parameter.value));
                }
            }
            else if constexpr (std::is_same_v<part_type, statement::if_form>) {
                text(part.condition, read);
            }
            else if constexpr (std::is_same_v<part_type, statement::loop_form>) {
                // A range-for calls its range's `begin` and `end`.
                text(part.condition, !part.range_parameter ? read
                     : keeps_value(part.range_parameter->passing) ? uncertain : written);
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
            for (const auto& parsed : interpolated_texts(text, token)) {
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
        if (std::ranges::find(const_captures_, value.text) != const_captures_.end()) {
            if (how.call != nullptr) {
                const auto candidates = types_.callees(text, *how.call, point_);
                how.written = std::ranges::any_of(candidates.functions,
                    [&](const ir_declaration* function) {
                        const auto* found = candidates.parameter_for(*function, how.argument);
                        return found != nullptr && (found->passing == passing_style::inout ||
                                                    found->passing == passing_style::out);
                    });
            }
            changed_ = changed_ || how.written;
            return;
        }
        if (how.call != nullptr) {
            const auto candidates = types_.callees(text, *how.call, point_);
            const auto unknown = candidates.unseen_function || candidates.functions.empty();
            // The receiver of a call of a member that no function here is.
            if (unknown && how.uncertain && how.argument == 0) {
                how.changed = false;
            }
            else {
                how.changed = unknown ||
                    !std::ranges::all_of(candidates.functions, [&](const ir_declaration* function) {
                        const auto* found = candidates.parameter_for(*function, how.argument);
                        return found != nullptr && keeps_value(found->passing) &&
                            (found->is_variadic || !how.spread) &&
                            copies_value(found->type, function->template_parameters);
                    });
                how.uncertain = how.uncertain && how.argument != 0;
            }
        }
        if (how.uncertain && !how.changed) {
            if (assume_const_) assumed_ = true;
            else how.changed = true;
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
            // Each element of a list initializes a part of the object, which
            // may refer to it.
            children(how);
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
            // A written result, as `v$.front() = 1`, writes its callee or
            // receiver; the receiver of a member call is its argument 0.
            if (how.written) {
                walk(text, callee, written);
            }
            else if (callee.kind == expression_kind::member) {
                walk(text, callee, use{false, &node, 0, false, false, true});
            }
            else {
                walk(text, callee, is_const_callable(text, callee) ? read : uncertain);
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
            walk(text, node.children.front(), how.written ? written : uncertainly(how));
            children(read, 1);
            return;
        case expression_kind::postfix: {
            const auto& op = tokens[node.op].text;
            const auto pointer = op == "*" ? is_pointer(text, node.children.front())
                                           : std::optional<bool>{};
            if (pointer && *pointer) {
                walk(text, node.children.front(), read);
                return;
            }
            // A dereference of a value of unknown type, which may be a pointer.
            if (op == "*" && !pointer) {
                walk(text, node.children.front(), how.written ? uncertain : uncertainly(how));
                return;
            }
            walk(text, node.children.front(),
                 op == "*" || op == "..." ? how : op == "~" ? read : written);
            return;
        }
        case expression_kind::prefix: {
            const auto reads = std::all_of(tokens.begin() + static_cast<std::ptrdiff_t>(node.first),
                tokens.begin() + static_cast<std::ptrdiff_t>(node.children.front().first),
                [](const expression_token& op) {
                    return op.text == "-" || op.text == "+" || op.text == "!" || op.text == "~";
                });
            walk(text, node.children.front(), reads ? read : written);
            return;
        }
        case expression_kind::argument: {
            const auto& op = tokens[node.op].text;
            walk(text, node.children.front(), op == "copy" || op == "in" ? read : written);
            return;
        }
        case expression_kind::binary: {
            // A stream `s << x` is changed, and so is the target of `s >> x`.
            const auto first = node.children.size() > 1 ? binary_operator(tokens, node, 1)
                                                        : std::string{};
            walk(text, node.children.front(), first == "<<" || first == ">>" ? changed : read);
            for (auto index = std::size_t{1}; index < node.children.size(); ++index) {
                walk(text, node.children[index],
                     binary_operator(tokens, node, index) == ">>" ? written : read);
            }
            return;
        }
        case expression_kind::assignment: {
            // `v = x` initializes or assigns a `v` of its known type, which may refer to `x`.
            const auto& target = node.children[0];
            const auto type = tokens[node.op].text == "=" ? types_.type_of(text, target, point_)
                                                          : std::nullopt;
            walk(text, target, written);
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
            walk(text, node.children.front(), uncertain);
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
        case expression_kind::fold: {
            // Each operand is used as the fold's operator uses its operands,
            // as above: that of a unary fold on both sides of it, and of a
            // binary fold on its own side.
            const auto& last = node.children.back();
            auto op = std::string{};
            for (auto at = last.first > node.op ? node.op + 1 : last.last;
                 at < (last.first > node.op ? last.first : node.op); ++at) {
                op += tokens[at].text;
            }
            const auto assigns =
                op.ends_with('=') && op != "==" && op != "!=" && op != "<=" && op != ">=";
            for (const auto& operand : node.children) {
                const auto left = node.children.size() == 1 || operand.first < node.op;
                const auto right = node.children.size() == 1 || operand.first > node.op;
                walk(text, operand, (left && assigns) || (right && op == ">>") ? written
                                    : left && (op == "<<" || op == ">>") ? changed : read);
            }
            return;
        }
        case expression_kind::alternative:
            children(changed);
            return;
        }
    }
};

}

auto unchanged_capture_lambdas(const ir_program& program, const known_types& types,
                               const decisions* decided) -> capture_lambdas {
    auto result = capture_lambdas{};
    ir_detail::visit_declarations(program.declarations, [&](const ir_declaration& declaration) {
        if (!is_function_expression_name(declaration.name)) return;
        const auto* expression = find_function_expression(program.function_expressions,
                                                          declaration.name);
        if (expression == nullptr || expression->captures.empty()) return;
        // A decision round found that the body changes a capture.
        if (const auto node = declaration_node(declaration);
            decided != nullptr && node && decided->keep_mutable(*node)) {
            return;
        }
        auto finder = capture_change_finder{*expression, types, program.function_expressions,
                                            decided != nullptr && !decided->at_bound()};
        if (finder.changes(declaration)) return;
        result.unchanged.insert(declaration.symbol);
        if (finder.assumed()) result.assumed_const.insert(declaration.symbol);
    });
    return result;
}

}
