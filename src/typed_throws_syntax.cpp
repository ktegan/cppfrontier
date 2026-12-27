#include "typed_throws_syntax.hpp"

#include "diagnostic_codes.hpp"
#include "parser_context.hpp"

#include <string>
#include <string_view>
#include <utility>

namespace cppfrontier::parser_detail {

namespace {

// Why the function cannot return a `std::expected`, or empty.
auto unsuitable(const declaration& function) -> std::string_view {
    if (function.name == "main") return "'main', which has no caller to deal with it";
    if (function.name == "operator=") return "a constructor, an assignment or a destructor, which returns no value";
    switch (function.deduction) {
    case return_deduction::by_forwarding_typed:
    case return_deduction::by_forwarding:
    case return_deduction::by_forwarding_ref:
        return "a function that returns by 'forward', since a std::expected holds no reference";
    case return_deduction::none:
        if (function.type.empty() || !function.type.is_wildcard()) return {};
        [[fallthrough]];
    default: return "a function with a deduced return type";
    }
}

// `throw(e)` as `return (e)`, which fails.
auto return_error(statement& value, const token_cursor& context) -> void {
    const auto text = std::move(value.as<statement::expression_form>().text);
    const auto& tokens = text.tree().tokens;
    const auto open = tokens[0].leading.size() + tokens[0].text.size() + tokens[1].leading.size();
    auto end = std::size_t{0};
    for (const auto& token : tokens) {
        if (token.text != ";") end += token.leading.size() + token.text.size();
    }
    value.kind = statement_kind::return_statement;
    value.is_failure = true;
    value.as<statement::expression_form>().text = context.expression(text.source().substr(open, end - open), text.position_of(1));
}

auto throws_value(const statement& value) -> bool {
    if (value.kind != statement_kind::expression) return false;
    const auto& tokens = value.as<statement::expression_form>().text.tree().tokens;
    return tokens.size() > 1 && keyword_text(tokens[0]) == "throw" && tokens[1].text == "(";
}

auto return_errors(statement_list& statements, bool in_try, token_cursor& context) -> void {
    for (auto& current : statements) {
        if (throws_value(*current)) {
            if (in_try) {
                context.add_diagnostic("typed-throws-try", diagnostic_severity::error, current->span,
                                       "'throw(value)' in a function declared 'throws(E)' returns the error, "
                                       "so the handlers of this 'try' would not catch it - throw it outside "
                                       "the 'try' block, or in a handler");
            }
            return_error(*current, context);
        }
        if (current->kind == statement_kind::try_statement) {
            auto& form = current->as<statement::block_form>();
            return_errors(form.body, true, context);
            for (auto& handler : form.handlers) return_errors(handler.body, in_try, context);
            continue;
        }
        for_each_nested_list(*current, [&](statement_list& nested) { return_errors(nested, in_try, context); });
    }
}

}

auto succeeds_with_nothing(const declaration& function) -> bool {
    return !function.error_type.empty() && success_type(function).is_void();
}

auto return_expected(declaration& function, token_cursor& context) -> void {
    if (function.error_type.empty()) return;
    if (const auto problem = unsuitable(function); !problem.empty()) {
        context.add_diagnostic(typed_throws_signature_code, diagnostic_severity::error, function.error_type.span,
                               "'throws(E)' cannot declare " + std::string{problem});
        function.error_type = {};
        return;
    }
    auto value = function.type.empty() ? parse_type("void") : std::move(function.type);
    function.type = expected_type(std::move(value), function.error_type);
}

auto return_errors(declaration& function, token_cursor& context) -> void {
    if (function.error_type.empty() || !function.block_body) return;
    return_errors(function.block_body->statements, false, context);
}

auto return_success(declaration& function, const token_cursor& context) -> void {
    if (!succeeds_with_nothing(function) || !function.block_body) return;
    auto& statements = function.block_body->statements;
    for_each_return(statements, [&](statement& current, bool valued) {
        if (!valued) current.as<statement::expression_form>().text = context.expression("()");
    });
    if (!statements.empty() && statements.back()->kind == statement_kind::return_statement) return;
    const auto end = function.block_body->span.end;
    auto& last = statements.emplace_back(std::make_unique<statement>(statement_kind::return_statement));
    last->span = {end, end};
    last->as<statement::expression_form>().text = context.expression("()");
}

}
