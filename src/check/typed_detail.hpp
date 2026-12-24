#pragma once

// Shared by the typed checks that read each expression text of the program
// with the types Clang gives its operands: check/operand_types.cpp and
// check/pointer_checks.cpp.

#include "../interpolation.hpp"
#include "../source_nodes.hpp"
#include "check.hpp"
#include "../facts.hpp"

#include "safety_detail.hpp"

#include "../generated_members.hpp"

namespace cppfrontier::typed_detail {

// Where token `index` of `text` is written, or `fallback`.
inline auto token_at(const expression_text& text, std::size_t index, source_span fallback) -> source_span {
    if (const auto* rewritten = text.rewritten_at(index)) return rewritten->span;
    const auto begin = text.position_of(index);
    if (!begin) return fallback;
    auto end = *begin;
    end.column += static_cast<std::uint32_t>(text.tokens[index].text.size());
    return {*begin, end};
}

// The text of `node` as written, `x$` for a capture's `_0`.
inline auto spelled(const expression_text& text, const expression& node) -> std::string {
    auto result = std::string{};
    const auto word = [](char value) { return std::isalnum(static_cast<unsigned char>(value)) != 0 || value == '_'; };
    for (auto index = node.first; index < node.last; ++index) {
        const auto* rewritten = text.rewritten_at(index);
        const auto& token = rewritten != nullptr ? rewritten->written : text.tokens[index].text;
        // Adjacent string literals, `"a" "b"`, are spelled apart, and so is a
        // word after an operand, `(x) as T`.
        if (!result.empty() && !token.empty() &&
            ((word(token.front()) &&
              (word(result.back()) || std::string_view{")]$\"'"}.find(result.back()) != std::string_view::npos)) ||
             (index > node.first && text.tokens[index - 1].kind == expression_token_kind::string &&
              text.tokens[index].kind == expression_token_kind::string))) {
            result += ' ';
        }
        result += token;
    }
    return result;
}

// The text of `node` as the source writes it, with the whitespace and
// comments between its tokens, a line break as a space.
inline auto written(const expression_text& text, const expression& node) -> std::string {
    auto result = std::string{};
    for (auto index = node.first; index < node.last; ++index) {
        const auto& token = text.tokens[index];
        if (index > node.first) result += token.leading.find('\n') == std::string::npos ? token.leading : " ";
        const auto* rewritten = text.rewritten_at(index);
        result += rewritten != nullptr ? rewritten->written : token.spelling.empty() ? token.text : token.spelling;
    }
    return result;
}

// The name of the template that `type`, a class template specialization, is
// made from, `std::expected`, or of another class; empty for no class.
inline auto template_name(const facts& known, const type_info& type) -> std::string {
    if (!type.declaration) return {};
    // A specialization names its template or itself, `std::optional<int>`.
    auto name = known.decl(*type.declaration).qualified_name;
    if (const auto open = name.find('<'); open != std::string::npos) name.resize(open);
    return name;
}

// Whether `node` is an integer or floating-point literal, possibly
// parenthesized or negated, `(-1)`.
inline auto number_literal(const expression_text& text, const expression& node) -> bool {
    const auto& written = ungrouped(text.tokens, node);
    const auto& literal = written.kind == expression_kind::prefix && text.tokens[written.op].text == "-" &&
            written.children.size() == 1
        ? ungrouped(text.tokens, written.children.front()) : written;
    return literal.kind == expression_kind::literal && literal.last == literal.first + 1 &&
        text.tokens[literal.first].kind == expression_token_kind::number;
}

// Each expression text of the program in each context it is compiled in:
// `visit(text, span, point)` reads the facts in `context()`.
class typed_texts {
public:
    explicit typed_texts(const check_input& input) : facts_{*input.types}, scopes_{input.scopes} {
        ir_detail::visit_declarations(input.program.declarations, [&](const ir_declaration& value) {
            if (!is_function_expression_name(value.name)) declarations_.push_back(&value);
        });
    }

    // Calls `check(declaration, body, found)` for each declaration of the
    // program in each context of the declaration its code is bound in, and
    // returns the diagnostics `found`, each reported in several contexts
    // once. A generated member may share its source member's body, which
    // `body` is false for but once.
    template<class Check>
    auto each_declaration(const ir_program& program, const Check& check) -> std::vector<diagnostic> {
        auto result = std::vector<diagnostic>{};
        auto bodies = std::set<const function_body*>{};
        ir_detail::visit_declarations(program.declarations, [&](const ir_declaration& declaration) {
            const auto body = declaration.function_statements &&
                bodies.insert(declaration.function_statements.get()).second;
            const auto entity = entity_of(declaration);
            const auto run = [&](context_id context) {
                context_ = context;
                auto found = std::vector<diagnostic>{};
                check(declaration, body, found);
                return found;
            };
            const auto found = entity ? for_each_instantiation(facts_, *entity, run) : run(pattern_context);
            result.insert(result.end(), found.begin(), found.end());
        });
        return result;
    }

    [[nodiscard]] auto context() const -> context_id { return context_; }

    // The type of `node` in this context, or null; null for a dependent one.
    [[nodiscard]] auto type_at(const std::optional<cpp2_ref>& node) const -> const type_info* {
        const auto type = node ? facts_.type_of(*node, context_) : std::nullopt;
        if (!type) return nullptr;
        const auto& found = facts_.type(*type);
        return found.dependent ? nullptr : &found;
    }
    // The type of `node` of `text`, as its own kind of node or else as an
    // expression, as for the keyword `nullptr`, or a capture, `x$`.
    [[nodiscard]] auto type_at(const expression_text& text, const expression& node) const -> const type_info* {
        if (const auto* found = type_at(expression_node(text, node))) return found;
        for (const auto kind : {node_kind::expression, node_kind::capture}) {
            if (kind == node_kind_of(node)) continue;
            if (const auto* found = type_at(expression_node(text, node.first, node.last, kind))) return found;
        }
        return nullptr;
    }

    [[nodiscard]] auto callee_at(const std::optional<cpp2_ref>& node) const -> std::optional<callee_info> {
        return node ? facts_.callee(*node, context_) : std::nullopt;
    }

    // Whether `node` is a value, of which the facts know the value category.
    [[nodiscard]] auto is_value(const expression_text& text, const expression& node) const -> bool {
        for (const auto kind : {node_kind_of(node), node_kind::expression, node_kind::capture}) {
            const auto found = expression_node(text, node.first, node.last, kind);
            if (found && facts_.category(*found, context_)) return true;
        }
        return false;
    }

    [[nodiscard]] auto known() const -> const facts& { return facts_; }
    [[nodiscard]] auto scopes() const -> const scope_model& { return scopes_; }

private:
    const facts& facts_;
    const scope_model& scopes_;
    std::vector<const ir_declaration*> declarations_;
    context_id context_ = pattern_context;

    // The declaration whose contexts the code of `declaration` is bound in:
    // a function expression's is the innermost declaration it is written in.
    [[nodiscard]] auto entity_of(const ir_declaration& declaration) const -> std::optional<cpp2_ref> {
        if (!is_function_expression_name(declaration.name)) return declaration_node(declaration);
        const auto contains = [](source_span outer, source_span inner) {
            return outer.begin <= inner.begin && inner.end <= outer.end;
        };
        const ir_declaration* found = nullptr;
        for (const auto* value : declarations_) {
            if (value->span.begin.column >= generated_column || !contains(value->span, declaration.span)) continue;
            if (found == nullptr || contains(found->span, value->span)) found = value;
        }
        return found != nullptr ? declaration_node(*found) : std::nullopt;
    }
};

// Calls `visit(text, span, point)` with each expression text of
// `declaration` (`safety_detail::visit_declaration_texts`), its body's only
// with `body`, and a function expression's captures, which the code it is
// written in evaluates.
template<class Visit>
auto declaration_texts(const check_input& input, const ir_declaration& declaration, bool body, const Visit& visit)
    -> void {
    auto visited = std::set<const function_body*>{};
    if (!body && declaration.function_statements) visited.insert(declaration.function_statements.get());
    safety_detail::visit_declaration_texts(declaration, input.scopes, visit, visited);
    if (!is_function_expression_name(declaration.name)) return;
    for (const auto& expression : input.program.function_expressions) {
        if (expression.name != declaration.name) continue;
        for (const auto& capture : expression.captures) visit(capture.expression, declaration.span, scope_point{});
    }
}

// The one expression of `text`, grouping parentheses included, or null.
inline auto whole(const expression_text& text) -> const expression* {
    const auto end = !text.tokens.empty() && text.tokens.back().text == ";" ? text.tokens.size() - 1
                                                                            : text.tokens.size();
    const auto& children = text.root.children;
    return children.size() == 1 && children.front().first == 0 && children.front().last == end
        ? &children.front() : nullptr;
}

// Calls `visit(text, node)` with `node` and each node in it, also those of
// the interpolations of its string literals, which are texts of their own.
template<class Visit>
auto visit_nodes(const expression_text& text, const expression& node, const Visit& visit) -> void {
    visit(text, node);
    if (node.kind == expression_kind::literal) {
        for (auto index = node.first; index < node.last; ++index) {
            if (text.tokens[index].kind != expression_token_kind::string) continue;
            for (const auto& nested : interpolated_texts(text, index)) visit_nodes(nested, nested.root, visit);
        }
    }
    for (const auto& child : node.children) visit_nodes(text, child, visit);
}

// The node whose facts describe `node`: a call's, an operator's at its
// token, or the expression's.
[[nodiscard]] inline auto primary(const expression_text& text, const expression& node) -> std::optional<cpp2_ref> {
    if ((node.kind == expression_kind::binary || node.kind == expression_kind::assignment) &&
        node.children.size() == 2) {
        const auto at = node.children[0].last;
        return expression_node(text, at, at + 1, node_kind::operator_);
    }
    if ((node.kind == expression_kind::postfix || node.kind == expression_kind::prefix) &&
        node.children.size() == 1) {
        return expression_node(text, node.op, node.op + 1, node_kind::operator_);
    }
    return expression_node(text, node);
}

// The nodes that may hold `written`'s facts, the primary first, then
// those of the parentheses around it, inside out.
[[nodiscard]] inline auto candidates(const expression_text& text, const expression& written)
    -> std::vector<cpp2_ref> {
    auto levels = std::vector<const expression*>{&written};
    while (levels.back()->kind == expression_kind::group && levels.back()->children.size() == 1 &&
           !is_list_group(text.tokens, *levels.back())) {
        levels.push_back(&levels.back()->children.front());
    }
    auto result = std::vector<cpp2_ref>{};
    for (auto level = levels.rbegin(); level != levels.rend(); ++level) {
        const auto& node = **level;
        if (const auto found = primary(text, node)) result.push_back(*found);
        for (const auto kind : {node_kind_of(node), node_kind::expression, node_kind::call}) {
            if (const auto found = expression_node(text, node.first, node.last, kind)) result.push_back(*found);
        }
    }
    return result;
}

// Whether the qualified name `qualified` names `name`, possibly with
// template arguments, as `ns::first<int>` names `first`.
[[nodiscard]] inline auto names(std::string_view qualified, std::string_view name) -> bool {
    const auto ends = [&](std::string_view value) {
        return value.ends_with(name) &&
            (value.size() == name.size() || value.substr(0, value.size() - name.size()).ends_with("::"));
    };
    if (ends(qualified)) return true;
    auto depth = 0;
    for (auto at = qualified.size(); qualified.ends_with('>') && at-- > 0;) {
        if (qualified[at] == '>') ++depth;
        else if (qualified[at] == '<' && --depth == 0) return ends(qualified.substr(0, at));
    }
    return false;
}

// Whether `name` is declared in the standard library or in the Cpp2 runtime.
[[nodiscard]] inline auto library(std::string_view name) -> bool {
    return name.starts_with("std::") || name.starts_with("__gnu_cxx::") || name.starts_with("cpp2::");
}

// A call's object, if its callee takes one, and the arguments of its
// parameters in order: `x` of `x.f(a)` is the object of a member
// function or the first argument of a free one, and so is the left
// operand of an operator.
[[nodiscard]] inline auto operands(const expression_text& text, const expression& node, const callee_info& callee)
    -> std::pair<const expression*, std::vector<const expression*>> {
    auto arguments = std::vector<const expression*>{};
    const expression* object = nullptr;
    const auto add = [&](const expression& value) {
        if (callee.object && object == nullptr && arguments.empty()) object = &value;
        else arguments.push_back(&value);
    };
    switch (node.kind) {
    case expression_kind::call: {
        if (text.tokens[node.op].text != "(" || node.children.empty()) break;
        const auto& called = node.children.front();
        if (called.kind == expression_kind::member && called.children.size() == 2 &&
            text.tokens[called.op].text == "." && !callee.constructor) {
            add(called.children.front());
        }
        else if (callee.object) object = &called;  // `f()` of a function object or an implicit `this`
        for (std::size_t index = 1; index < node.children.size(); ++index) arguments.push_back(&node.children[index]);
        break;
    }
    case expression_kind::subscript:
    case expression_kind::binary:
    case expression_kind::assignment:
        for (const auto& child : node.children) add(child);
        break;
    case expression_kind::postfix:
    case expression_kind::prefix:
    case expression_kind::is_as:
        if (!node.children.empty()) add(node.children.front());
        break;
    default: break;
    }
    return {object, std::move(arguments)};
}

}  // namespace cppfrontier::typed_detail
