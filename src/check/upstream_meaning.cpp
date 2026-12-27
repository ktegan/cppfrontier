// The check behind `-upstream-warnings`: code that both cppfrontier and
// upstream cppfront accept and give different meanings, which a program
// moved from cppfront may rely on (`upstream-meaning`).

#include "program_texts.hpp"
#include "typed_detail.hpp"

namespace cppfrontier {

namespace {

constexpr auto upstream_meaning_code = "upstream-meaning";

using safety_detail::token_span;
using typed_detail::written;

// Whether cppfront reads the value of an `is` test that begins with `token`
// as an expression, to its end. It reads a name, a keyword, `*` and `const`
// as the start of a type.
auto begins_expression(const expression_token& token) -> bool {
    return token.kind != expression_token_kind::identifier && token.text != "*" &&
        token.text != "true" && token.text != "false" && token.text != "nullptr" && token.text != "const";
}

// `x is 1 && y is 2`: a binary operator after the value of an `is` test,
// which cppfront reads as part of the value.
auto check_is_operands(const parsed_expression& text, source_span span, std::vector<diagnostic>& diagnostics)
    -> void {
    const auto& tree = text.tree();
    // `end` is where the operands of the binary operators around `node` end.
    const auto walk = [&](const auto& self, const expression& node, std::size_t end) -> void {
        const auto test = node.kind == expression_kind::is_as && tree.tokens[node.op].text == "is";
        if (test && node.last < end && begins_expression(tree.tokens[node.op + 1])) {
            const auto subject = written(tree, node.children[0]);
            const auto value = written(tree, node.children[1]);
            diagnostics.push_back({upstream_meaning_code, diagnostic_severity::warning,
                token_span(text, node.op, span),
                "this is '(" + subject + " is " + value + ") " + tree.tokens[node.last].text +
                " ...', and in cppfront '" + subject + " is (" + value + " " + tree.tokens[node.last].text +
                " ...)' - write the parentheses"});
        }
        for (const auto& child : node.children) {
            self(self, child, node.kind == expression_kind::binary ? std::max(end, node.last) : child.last);
        }
    };
    walk(walk, tree.root, tree.root.last);
}

auto check_loop(const statement& value, const statement::loop_form& loop, const scope_model& scopes,
                std::vector<diagnostic>& diagnostics) -> void {
    if (!loop.range_parameter) return;
    const auto& tree = loop.condition.tree();
    // `for (v) do`: one value in parentheses; `(xs...)` is a list in both.
    const auto& range = tree.root.children.front();
    if (range.kind == expression_kind::group && range.children.size() == 1 &&
        !is_list_group(tree.tokens, range)) {
        const auto inside = written(tree, range.children.front());
        diagnostics.push_back({upstream_meaning_code, diagnostic_severity::warning,
            token_span(loop.condition, range.first, value.span),
            "this loop iterates over '" + inside + "', and in cppfront over a list whose one element is '" +
            inside + "' - write 'for " + inside + "'"});
    }
    // `for v next i++ do (copy i)`: the `next` clause names an enclosing `i`.
    for_each_mention(loop.next.tree(), scopes, [&](const mention& found) {
        if (found.function_name || found.name() != loop.range_parameter->name) return;
        diagnostics.push_back({upstream_meaning_code, diagnostic_severity::warning,
            token_span(loop.next, found.path.front(), value.span),
            "'" + found.name() + "' in this 'next' clause is the one declared outside the loop, and in "
            "cppfront the loop's parameter - give one of them another name"});
    });
}

}

auto check_upstream_meaning(const check_input& input, std::vector<diagnostic>& diagnostics) -> void {
    if (!input.options.upstream_warnings) return;
    safety_detail::visit_texts(input.program, input.scopes,
        [&](const parsed_expression& text, source_span span, scope_point) {
            check_is_operands(text, span, diagnostics);
        });
    ir_detail::visit_declarations(input.program.declarations, [&](const ir_declaration& declaration) {
        if (declaration.is_generated || !declaration.function_statements) return;
        ir_detail::visit_statements(declaration.function_statements->statements, [&](const statement& value) {
            if (const auto* loop = std::get_if<statement::loop_form>(&value.form)) {
                check_loop(value, *loop, input.scopes, diagnostics);
            }
        });
    });
}

}
