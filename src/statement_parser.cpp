#include "parser_context.hpp"
#include "cpp1_text.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <map>
#include <optional>
#include <utility>

namespace cppfrontier::parser_detail {

namespace {

auto is_operand_token(const token& value) -> bool {
    return value.kind == token_kind::identifier ||
        value.kind == token_kind::keyword ||
        value.kind == token_kind::integer_literal ||
        value.kind == token_kind::string_literal ||
        value.kind == token_kind::character_literal;
}

auto is_statement_keyword(const token& word, bool comprehension) -> bool {
    return word.kind == token_kind::keyword &&
        (word.text == "return" || word.text == "break" || word.text == "continue" ||
         word.text == "while" || word.text == "do" ||
         (!comprehension && (word.text == "if" || word.text == "for")));
}

// A statement keyword after a complete operand begins the statement after
// one missing its `;`, as in `x := 1 return x;`, unless a statement keyword
// already stands in the statement, as in `x := for r do (i) for ...`. With
// the `comprehension` experiment an `if` guard and a nested `for` follow an
// operand.
auto begins_statement_after_operand(const token_list& tokens, std::size_t position,
                                    bool comprehension) -> bool {
    const auto& word = tokens[position];
    // A declaration `name: ...` or `name := ...` also begins a statement.
    const auto declares = is_declaration_name(word) && position + 1 < tokens.size() &&
        (tokens[position + 1].text == ":" || tokens[position + 1].text == ":=");
    if (position == 0 || word.text == "do" ||
        (!declares && !is_statement_keyword(word, comprehension))) {
        return false;
    }
    const auto& previous = tokens[position - 1];
    return previous.kind == token_kind::identifier ||
        previous.kind == token_kind::integer_literal ||
        previous.kind == token_kind::string_literal ||
        previous.kind == token_kind::character_literal ||
        previous.kind == token_kind::pointer_dereference || previous.text == ")" ||
        previous.text == "]" || previous.text == "}" || previous.text == "++" || previous.text == "--" ||
        previous.text == "this" || previous.text == "true" || previous.text == "false" ||
        previous.text == "nullptr";
}

auto is_single_operand_expression(const token_list& tokens, std::size_t begin, std::size_t end)
    -> bool {
    if (end > begin && tokens[end - 1].text == ";") --end;
    if (begin >= end) return false;
    auto position = begin;
    if (tokens[position].text == "(") {
        const auto close = bracket_close(tokens, position, end);
        if (!close || *close + 1 != end) return false;
        ++position;
        if (position >= *close) return false;
        if (!is_operand_token(tokens[position])) return false;
        ++position;
        return position == *close;
    }
    if (!is_operand_token(tokens[position])) return false;
    // A function expression statement declares an unused lambda, as upstream allows.
    if (is_function_expression_name(tokens[position].text)) return false;
    ++position;
    if (position == end) return true;
    if (tokens[position].kind != token_kind::punctuation) return false;
    if (tokens[position].text == "." || tokens[position].text == "->") {
        ++position;
        return position + 1 == end && is_operand_token(tokens[position]);
    }
    return false;
}

// The operand or `do` that directly follows the postfix expression that
// begins [begin, end), which no statement has.
auto malformed_statement_operand(const token_list& tokens, std::size_t begin,
                                 std::size_t end) -> std::optional<std::size_t> {
    auto position = begin;
    if (position < end && tokens[position].text == "static" &&
        position + 1 < end && is_declaration_name(tokens[position + 1])) {
        ++position;
    }
    if (position >= end || !is_operand_token(tokens[position])) return std::nullopt;
    if (tokens[position].text == "return") return std::nullopt;
    ++position;
    while (position < end) {
        if (tokens[position].text == "." || tokens[position].text == "->" ||
            tokens[position].text == "::") {
            ++position;
            if (position >= end || !is_operand_token(tokens[position])) return std::nullopt;
            ++position;
            continue;
        }
        if (tokens[position].text == "(" || tokens[position].text == "[") {
            const auto close = bracket_close(tokens, position, end);
            if (!close) return std::nullopt;
            position = *close + 1;
            continue;
        }
        // A template's type in a Cpp1 declaration, `std::vector<int> v;`.
        if (tokens[position].text == "<") {
            const auto close = angle_close(tokens, position, end);
            if (close && *close + 2 < end && is_declaration_name(tokens[*close + 1])) {
                const auto& after = tokens[*close + 2].text;
                if (after == ";" || after == "=" || after == "{" || after == "(") {
                    return *close + 1;
                }
            }
        }
        break;
    }
    if (position >= end) return std::nullopt;
    const auto& next = tokens[position];
    if (is_operand_token(next) || next.text == "do") return position;
    return std::nullopt;
}

struct local_declaration_prefix final {
    std::size_t name = 0;
    bool is_static = false;
};

auto local_declaration_prefix_at(const token_list& tokens, std::size_t begin,
                                 std::size_t end) -> local_declaration_prefix {
    auto result = local_declaration_prefix{begin, false};
    if (begin < end && tokens[begin].text == "static" &&
        begin + 1 < end && is_declaration_name(tokens[begin + 1])) {
        result.name = begin + 1;
        result.is_static = true;
    }
    return result;
}

// Whether the declaration named at `name` is of a function, a type or a
// namespace, possibly a template or with metafunctions.
auto declares_function_type_or_namespace(const token_list& tokens, std::size_t name) -> bool {
    if (name + 2 >= tokens.size() || !is_declaration_name(tokens[name]) ||
        tokens[name + 1].text != ":") {
        return false;
    }
    const auto& kind = tokens[name + 2];
    return kind.text == "(" || kind.text == "<" || kind.text == "@" ||
        (kind.kind == token_kind::keyword && kind.text == "namespace") ||
        is_type_kind(tokens, name + 2);
}

auto source_text_between(const token_list& tokens, std::size_t begin, std::size_t end,
                         const token_cursor& context) -> std::string {
    if (begin >= end || begin >= tokens.size()) return {};
    end = std::min(end, tokens.size());
    return context.source_at(tokens[begin].span.begin, tokens[end - 1].span.end);
}

// The source of tokens `begin` to `end` without a final `;`, so a comment
// before the `;` is not part of the text.
auto statement_text_between(const token_list& tokens, std::size_t begin, std::size_t end,
                            const token_cursor& context) -> std::string {
    end = std::min(end, tokens.size());
    while (end > begin && tokens[end - 1].text == ";") --end;
    return source_text_between(tokens, begin, end, context);
}

struct local_alias_prefix final {
    std::size_t type_begin = 0;
    std::size_t type_end = 0;
    std::size_t value_begin = 0;
    std::vector<template_parameter> template_parameters;
    std::optional<std::size_t> requires_clause;
    bool is_type_alias = false;
    bool is_namespace_alias = false;
    bool is_concept = false;
};

auto parse_local_alias_prefix(token_cursor& context, const token_list& tokens,
                              std::size_t name, std::size_t end)
    -> std::optional<local_alias_prefix> {
    auto position = name + 2;
    auto result = local_alias_prefix{};
    if (position < end && tokens[position].text == "<") {
        if (!context.template_parameters(position, result.template_parameters)) return std::nullopt;
    }
    if (position < end && tokens[position].kind == token_kind::keyword &&
        tokens[position].text == "concept") {
        result.is_concept = true;
        return result;
    }
    if (position < end && is_type_kind(tokens, position)) {
        result.is_type_alias = true;
        ++position;
    }
    else if (position < end && tokens[position].kind == token_kind::keyword &&
             tokens[position].text == "namespace") {
        result.is_namespace_alias = true;
        ++position;
    }
    else if (position < end && tokens[position].text != "requires" &&
             tokens[position].text != "==") {
        result.type_begin = position;
        result.type_end = type_end(tokens, position, end,
                                   context.experiment_enabled("type-operators"));
        if (result.type_end <= result.type_begin || result.type_end > end) return std::nullopt;
        position = result.type_end;
    }
    if (position < end && tokens[position].kind == token_kind::keyword &&
        tokens[position].text == "requires") {
        result.requires_clause = position;
        position = context.find_top_level(position + 1, end, angle_rule::expression,
            [&](std::size_t at) { return tokens[at].text == "=="; });
    }
    if (position >= end || tokens[position].text != "==") return std::nullopt;
    result.value_begin = position + 1;
    return result.value_begin <= end ? std::optional{result} : std::nullopt;
}

enum class step : std::uint8_t { next, stop, unhandled };

auto is_builtin_type_name(std::string_view name) -> bool {
    static constexpr auto names = std::array<std::string_view, 23>{
        "i8", "i16", "i32", "i64", "u8", "u16", "u32", "u64", "uint", "bool", "char",
        "char8_t", "char16_t", "char32_t", "wchar_t", "short", "int", "long", "float",
        "double", "signed", "unsigned", "void"};
    return std::find(names.begin(), names.end(), name) != names.end();
}

// Whether a `break` or `continue` in `statements` names `label`, outside
// nested loops with that label.
auto uses_label(const statement_list& statements, const std::string& label) -> bool {
    return std::any_of(statements.begin(), statements.end(), [&](const auto& current) {
        if (const auto* jump = std::get_if<statement::jump_form>(&current->form);
            jump && jump->label == label) {
            return true;
        }
        if (const auto* loop = std::get_if<statement::loop_form>(&current->form);
            loop && loop->label == label) {
            return false;
        }
        auto found = false;
        for_each_nested_list(*current, [&](const auto& nested) {
            found = found || uses_label(nested, label);
        });
        return found;
    });
}

// The first `return`, or `break`/`continue` targeting a loop outside the
// deferred `statements`, which a defer body cannot run; `labels` names the
// loops entered inside the body.
auto escaping_jump(const statement_list& statements, std::vector<std::string> labels)
    -> const statement* {
    for (const auto& current : statements) {
        if (current->kind == statement_kind::return_statement) return current.get();
        if (const auto* jump = std::get_if<statement::jump_form>(&current->form)) {
            const auto inside = jump->label.empty()
                ? !labels.empty()
                : std::find(labels.begin(), labels.end(), jump->label) != labels.end();
            if (!inside) return current.get();
        }
        auto nested_labels = labels;
        if (const auto* loop = std::get_if<statement::loop_form>(&current->form)) {
            nested_labels.push_back(loop->label);
        }
        const statement* found = nullptr;
        for_each_nested_list(*current, [&](const statement_list& nested) {
            if (found == nullptr) found = escaping_jump(nested, nested_labels);
        });
        if (found != nullptr) return found;
    }
    return nullptr;
}

// Checks a statement, loop or catch parameter as a function parameter's
// passing and type. It is initialized where it is declared, by its
// initializer, an element or the exception, so it cannot be `out`, which
// would construct it, and the exception is an lvalue, so a catch parameter
// cannot be `move` or `forward`; `kind` names the parameter for the message.
auto check_statement_parameter(token_cursor& context, const parameter& value,
                               const token& head, std::string_view kind) -> void {
    context.check_parameter_qualifiers(value);
    if (value.is_variadic || !value.default_value.empty()) {
        context.add_diagnostic("statement-parameter-pack", diagnostic_severity::error,
                               value.name_span,
                               "a " + std::string{kind} +
                                   " parameter cannot be a pack or have a default");
    }
    if (value.passing == passing_style::out) {
        context.add_diagnostic("statement-parameter-out", diagnostic_severity::error, head.span,
                               "a " + std::string{kind} + " parameter cannot be 'out'");
    }
    else if (kind == "catch" && (value.passing == passing_style::move ||
                                 value.passing == passing_style::forward)) {
        context.add_diagnostic("catch-parameter-passing", diagnostic_severity::error, head.span,
                               "a catch parameter cannot be 'move' or 'forward' - "
                               "use 'copy' to own the exception, or 'inout' to change it");
    }
}

// Reports each `break` or `continue` in `statements` naming no enclosing
// loop, numbers each labeled loop, and the jumps to it, by the earlier loops
// of the function with its label, and marks the jumps from nested loops. A
// jump names the innermost enclosing loop with its label; `loops` holds the
// enclosing loops, innermost last, and `counts` the loops of the function so
// far by label. A labeled loop whose name no jump uses is reported, unless a
// jump in it names no loop. `unknown` counts the jumps that name no loop.
auto check_jumps(token_cursor& context, statement_list& statements,
                 std::vector<statement::loop_form*>& loops,
                 std::map<std::string, std::size_t>& counts, std::size_t& unknown) -> void {
    for (const auto& current : statements) {
        if (auto* jump = std::get_if<statement::jump_form>(&current->form);
            jump != nullptr && !jump->label.empty()) {
            const auto target = std::find_if(loops.rbegin(), loops.rend(),
                [&](const auto* loop) { return loop->label == jump->label; });
            if (target != loops.rend()) {
                jump->label_instance = (*target)->label_instance;
                jump->crosses_loops = target != loops.rbegin();
                (*target)->needs_labels = (*target)->needs_labels || jump->crosses_loops;
            }
            else {
                const auto keyword = current->kind == statement_kind::break_statement
                    ? std::string{"break"} : std::string{"continue"};
                context.add_diagnostic("unknown-loop-label", diagnostic_severity::error,
                                       current->span,
                                       "a named " + keyword + " must use the name of an "
                                       "enclosing local loop label");
                ++unknown;
            }
        }
        auto* loop = std::get_if<statement::loop_form>(&current->form);
        if (loop != nullptr) {
            if (!loop->label.empty()) loop->label_instance = counts[loop->label]++;
            loops.push_back(loop);
        }
        const auto unknown_before = unknown;
        auto used = false;
        for_each_nested_list(*current, [&](statement_list& nested) {
            check_jumps(context, nested, loops, counts, unknown);
            used = used || (loop != nullptr && uses_label(nested, loop->label));
        });
        if (loop != nullptr) loops.pop_back();
        if (loop != nullptr && !loop->label.empty() && !used && unknown == unknown_before) {
            context.add_diagnostic(
                "unused-loop-label", diagnostic_severity::error, current->span,
                loop->label + ": a named loop must have its name used (did you forget 'break " +
                    loop->label + ";' or 'continue " + loop->label + ";'?)");
        }
    }
}

// Parses the statements of one block. Each statement form has its own member;
// `statement_begin` marks the start of the expression statement being scanned.
struct block_parser final {
    token_cursor& context;
    const token_list& tokens;
    std::vector<std::unique_ptr<statement>>& statements;
    std::size_t& index;
    const token& terminating_token;
    std::size_t depth;
    std::size_t statement_begin = index;
    bool saw_expression_start = false;
    // The `}` of the block of a `catch` reported as having no `try`.
    std::optional<std::size_t> orphan_handler_end;
    std::string current_label;
    // The last `if` an `else` attached to, which continues the else-if chain
    // of `chain_top`, so that each `else` walks only the chain's new links.
    const statement* chain_top = nullptr;
    statement::if_form* chain_end = nullptr;

    auto parse_block(std::vector<std::unique_ptr<statement>>& body, std::size_t& position,
                     const token& terminator, std::size_t nested_depth,
                     bool single_statement = false) -> void {
        statement_parser{context, tokens}.parse_block(
            body, position, terminator, nested_depth, single_statement);
    }

    auto is_terminator(const token& value) const -> bool {
        return value.text == terminating_token.text &&
            value.span.begin.line == terminating_token.span.begin.line &&
            value.span.begin.column == terminating_token.span.begin.column;
    }

    // Advances `index` to the first token at which `stop` holds outside
    // brackets, `requires` expressions and `inspect` expressions, or to the
    // last token.
    template<class Stop>
    auto skip_condition(Stop stop) -> void {
        const auto last = tokens.size() - 1;
        while (index < last && !stop(index)) {
            const auto& text = context.token_at(index).text;
            auto close = std::optional<std::size_t>{};
            if (text == "(" || text == "[") close = bracket_close(tokens, index, last);
            else if (text == "inspect" && !context.token_at(index).escaped_identifier) {
                // The alternatives follow the subject and `-> T` in braces.
                auto body = index + 1;
                while (body < last && context.token_at(body).text != "{" &&
                       context.token_at(body).text != ";" && context.token_at(body).text != "}") {
                    const auto& part = context.token_at(body).text;
                    const auto inner = part == "(" || part == "["
                        ? bracket_close(tokens, body, last) : std::nullopt;
                    body = inner ? *inner + 1 : body + 1;
                }
                if (context.token_at(body).text == "{") close = bracket_close(tokens, body, last);
            }
            else if (text == "requires") {
                auto body = index + 1;
                if (context.token_at(body).text == "(") {
                    if (const auto parameters = bracket_close(tokens, body, last)) {
                        body = *parameters + 1;
                    }
                }
                if (context.token_at(body).text == "{") close = bracket_close(tokens, body, last);
            }
            index = close ? *close + 1 : index + 1;
        }
    }

    auto parse_statement(const token& current) -> step;
    auto flush() -> void;
    auto check_condition(std::size_t begin, std::size_t end) -> bool;
    auto diagnose_empty_next(std::size_t keyword) -> void {
        context.add_diagnostic("missing-next-expression", diagnostic_severity::error,
                               context.token_at(keyword).span, "expected an expression after 'next'");
    }
    // A `next` clause in tokens [begin, end) is one expression or a list
    // `(a, b)`, each item checked as one.
    auto check_next(const parsed_expression& next, std::size_t begin, std::size_t end) -> void {
        // `next i++ next j++` writes a second clause.
        for (auto at = begin + 1, depth = std::size_t{0}; at < end; ++at) {
            const auto& text = context.token_at(at).text;
            if (text == "(" || text == "[" || text == "{") ++depth;
            else if ((text == ")" || text == "]" || text == "}") && depth > 0) --depth;
            else if (text == "next" && depth == 0 && at + 1 < end &&
                     context.token_at(at + 1).kind != token_kind::punctuation) {
                context.add_diagnostic("next-clause-list", diagnostic_severity::error,
                                       context.token_at(at).span,
                                       "a loop has one 'next' clause - a list "
                                       "'next (a, b)' runs each item in order");
                return;
            }
        }
        if (whole_list(next.tree()) == nullptr) {
            context.diagnose_juxtaposition(next, begin, end, true);
            return;
        }
        for (const auto& [first, last] : context.top_level_items(begin + 1, end - 1)) {
            const auto item = context.expression(
                context.source_at(context.token_at(first).span.begin,
                                  context.token_at(last - 1).span.end),
                context.token_at(first).span.begin);
            context.diagnose_juxtaposition(item, first, last, true);
        }
    }
    auto parse_using(const token& current) -> step;
    auto parse_loop_or_branch(const token& current, bool is_labeled_loop) -> step;
    auto parse_else(const token& current) -> step;
    auto parse_jump(const token& current) -> step;
    auto expect_semicolon(std::string_view what) -> void;
    auto missing_body_braces(std::string_view what, std::size_t condition_begin) -> step;
    auto diagnose_cpp1_for(std::size_t open) -> bool;
    auto missing_body(std::string_view code, const std::string& message,
                      std::size_t condition_begin) -> step;
    auto parse_return(const token& current) -> step;
    auto parse_try(const token& current) -> step;
    auto parse_compound(const token& current,
                        statement_kind kind = statement_kind::block) -> step;
    auto parse_defer(const token& current) -> step;
    auto parse_unsafe(const token& current) -> step;
    auto parse_statement_parameters(const token& current) -> step;
    auto parse_destructuring(const token& current) -> step;
    auto parse_let_else(const token& current) -> step;
    auto parse_contract(const token& current) -> step;
    auto parse_expression_statement(const token& current) -> step;
};

auto block_parser::parse_statement(const token& current) -> step {
    if (is_terminator(current)) return step::stop;
    if (current.text == "}") {
        ++index;
        return step::stop;
    }
    if (current.kind == token_kind::keyword && current.text == "using") {
        if (const auto result = parse_using(current); result != step::unhandled) return result;
    }

    const auto is_loop_or_branch = current.kind == token_kind::keyword &&
        (current.text == "while" || current.text == "do" || current.text == "for" || current.text == "if");
    const auto is_labeled_loop = is_declaration_name(current) &&
        context.token_at(index + 1).text == ":" &&
        context.token_at(index + 2).kind == token_kind::keyword &&
        (context.token_at(index + 2).text == "while" ||
         context.token_at(index + 2).text == "for" ||
         context.token_at(index + 2).text == "do");
    if (is_loop_or_branch || is_labeled_loop) return parse_loop_or_branch(current, is_labeled_loop);
    // `lp: (copy i := 0) while ...` puts a loop's statement parameters after its name.
    if (is_declaration_name(current) && context.token_at(index + 1).text == ":" &&
        context.token_at(index + 2).text == "(") {
        const auto close = bracket_close(tokens, index + 2, tokens.size() - 1);
        const auto& loop = context.token_at(close ? *close + 1 : index);
        if (close && loop.kind == token_kind::keyword &&
            (loop.text == "while" || loop.text == "for" || loop.text == "do")) {
            context.add_diagnostic(
                "labeled-statement-parameters", diagnostic_severity::error, current.span,
                current.text + ": a loop's statement parameters go before its name, as in '(" +
                    context.syntax_text(index + 3, *close) + ") " + current.text + ": " +
                    loop.text + " ...'");
            flush();
            index += 2;
            statement_begin = index;
            return step::next;
        }
    }
    if (is_declaration_name(current) && context.token_at(index + 1).text == ":" &&
        context.token_at(index + 2).kind == token_kind::keyword &&
        context.token_at(index + 2).text == "if") {
        context.add_diagnostic("labeled-if", diagnostic_severity::error, current.span,
                               current.text + ": only a 'while', 'do' or 'for' loop can have a name");
        flush();
        index += 2;
        return parse_loop_or_branch(context.token_at(index), false);
    }
    if (current.kind == token_kind::keyword && current.text == "else") return parse_else(current);
    // A `catch` with no `try` before it is reported, once for the handlers
    // that follow it, and its block read on.
    if (current.kind == token_kind::keyword && current.text == "catch") {
        if (!orphan_handler_end || index != *orphan_handler_end + 1) {
            context.add_diagnostic("catch-without-try", diagnostic_severity::error, current.span,
                                   "'catch' must follow a 'try' block");
        }
        orphan_handler_end.reset();
        ++index;
        if (context.token_at(index).text == "(") {
            if (const auto close = bracket_close(tokens, index, tokens.size() - 1)) {
                index = *close + 1;
            }
        }
        if (context.token_at(index).text == "{") {
            orphan_handler_end = bracket_close(tokens, index, tokens.size() - 1);
        }
        statement_begin = index;
        saw_expression_start = false;
        return step::next;
    }
    if (current.text == "break" || current.text == "continue") return parse_jump(current);
    if (current.text == ";") {
        if (statement_begin == index && !saw_expression_start) {
            context.add_diagnostic("empty-statement", diagnostic_severity::error, current.span,
                                   "empty statement is not allowed - remove extra semicolon");
        }
        ++index;
        flush();
        return step::next;
    }
    if (statement_begin == index && !saw_expression_start &&
        (context.diagnose_misplaced_access(index) || context.diagnose_cpp1_specifier(index))) {
        statement_begin = ++index;
        return step::next;
    }
    // A Cpp1 class or enumeration, `class S : B { };`, which ends at its `;`.
    if (statement_begin == index && !saw_expression_start && !current.escaped_identifier &&
        (current.text == "struct" || current.text == "class" || current.text == "union" ||
         current.text == "enum")) {
        if (const auto name = context.diagnose_cpp1_declaration(index, tokens.size())) {
            index = *name;
            while (index < tokens.size() - 1 && tokens[index].text != ";" &&
                   tokens[index].text != "}") {
                const auto close = detail::is_open_bracket(tokens[index].text)
                    ? bracket_close(tokens, index, tokens.size() - 1) : std::nullopt;
                index = close ? *close + 1 : index + 1;
            }
            if (tokens[index].text == ";") ++index;
            statement_begin = index;
            return step::next;
        }
    }
    if (current.text == "return") return parse_return(current);
    if (current.kind == token_kind::keyword && current.text == "try") return parse_try(current);
    // Cpp1 `switch (x) { ... }` and `goto label;`, which are reported and skipped.
    if ((current.text == "switch" || current.text == "goto") && !current.escaped_identifier &&
        statement_begin == index && !saw_expression_start) {
        context.add_diagnostic(
            "cpp1-statement", diagnostic_severity::error, current.span,
            current.text == "switch"
                ? "'switch' is not supported in Cpp2 - use an 'inspect' expression or 'if' "
                  "statements"
                : "'goto' is not supported in Cpp2 - name a loop and 'break' or 'continue' "
                  "it, as 'outer: while c { break outer; }'");
        index = context.find_top_level(index, tokens.size() - 1, angle_rule::expression,
            [&](std::size_t position) {
                return is_terminator(tokens[position]) || tokens[position].text == ";" ||
                    tokens[position].text == "{";
            });
        if (const auto& text = context.token_at(index).text; text == "{") {
            const auto close = bracket_close(tokens, index, tokens.size() - 1);
            index = close ? *close + 1 : tokens.size() - 1;
        }
        else if (text == ";") {
            ++index;
        }
        statement_begin = index;
        return step::next;
    }
    // `this: Base` declares a base subobject, which a function body cannot.
    if (current.kind == token_kind::keyword && current.text == "this" &&
        statement_begin == index &&
        (context.token_at(index + 1).text == ":" || context.token_at(index + 1).text == ":=")) {
        context.add_diagnostic("invalid-base", diagnostic_severity::error, current.span,
                               "'this: Base' declares a base subobject, which only a type can "
                               "have, not a function");
        index = context.find_top_level(index, tokens.size() - 1, angle_rule::expression,
            [&](std::size_t position) {
                return is_terminator(tokens[position]) || tokens[position].text == ";";
            });
        if (context.token_at(index).text == ";") ++index;
        statement_begin = index;
        return step::next;
    }
    // A contextual word that may begin a statement; an escaped name is none.
    const auto statement_word =
        current.kind == token_kind::identifier && !current.escaped_identifier;
    if (current.text == "{") return parse_compound(current);
    // `defer` begins a statement of its experiment. Without the experiment,
    // one before a block or an operand is parsed after naming the experiment.
    if (current.text == "defer" && statement_word && statement_begin == index && !saw_expression_start) {
        const auto& after = context.token_at(index + 1);
        const auto enabled = context.experiment_enabled("defer");
        if (after.text == "{" || enabled ||
            (after.kind != token_kind::punctuation && after.kind != token_kind::end_of_file)) {
            if (!enabled) {
                context.add_diagnostic("experiment-statement", diagnostic_severity::error,
                                       current.span, experiment_message("defer", "a statement", "defer"));
            }
            return parse_defer(current);
        }
    }
    // `unsafe` before a block begins an `unsafe` block; elsewhere it is a name.
    if (current.text == "unsafe" && statement_word && statement_begin == index && !saw_expression_start &&
        context.token_at(index + 1).text == "{") {
        return parse_unsafe(current);
    }
    if (current.text == "assert" && statement_word &&
        statement_begin == index && !saw_expression_start) {
        if (context.token_at(index + 1).text == "(" || context.token_at(index + 1).text == "<") {
            return parse_contract(current);
        }
        if (context.diagnose_unparenthesized_contract(index)) {
            index = context.find_top_level(index, tokens.size() - 1, angle_rule::expression,
                [&](std::size_t position) {
                    return is_terminator(tokens[position]) || tokens[position].text == ";";
                });
            if (context.token_at(index).text == ";") ++index;
            statement_begin = index;
            saw_expression_start = false;
            return step::next;
        }
    }
    // As upstream, `pre(...)` and `post(...)` begin a function's contracts only.
    if ((current.text == "pre" || current.text == "post") && statement_word &&
        statement_begin == index && !saw_expression_start &&
        (context.token_at(index + 1).text == "(" || context.token_at(index + 1).text == "<")) {
        context.add_diagnostic("invalid-contract", diagnostic_severity::error, current.span,
                               "only 'assert' contracts are allowed at statement scope - '" +
                                   current.text + "' goes after a function's parameters");
    }
    if (statement_begin == index && !saw_expression_start) {
        if (const auto result = parse_let_else(current); result != step::unhandled) return result;
    }
    if (current.text == "(" && statement_begin == index && !saw_expression_start) {
        if (const auto result = parse_statement_parameters(current); result != step::unhandled) {
            return result;
        }
        if (const auto result = parse_destructuring(current); result != step::unhandled) {
            return result;
        }
    }
    return parse_expression_statement(current);
}

// Whether [begin, end) begins with a function's parameter list, after any
// template parameter list.
auto is_function_signature(const token_list& tokens, std::size_t begin, std::size_t end) -> bool {
    if (begin < end && tokens[begin].text == "<") {
        const auto close = angle_close(tokens, begin, end);
        if (!close) return false;
        begin = *close + 1;
    }
    return begin < end && tokens[begin].text == "(";
}

// The statement keyword that the identifier `word` misspells, within two
// edits (a swap of neighbors is one), or none.
auto misspelled_keyword(const token& word) -> std::string_view {
    static constexpr auto keywords = std::array<std::string_view, 7>{
        "return", "break", "continue", "while", "throw", "inspect", "assert"};
    if (word.kind != token_kind::identifier || word.text.size() < 4) return {};
    const std::string_view text = word.text;
    for (const auto keyword : keywords) {
        if (detail::edit_distance(text, keyword) <= 2) return keyword;
    }
    return {};
}

auto block_parser::flush() -> void {
    if (statement_begin == index && !saw_expression_start) return;
    if (context.diagnose_incomplete_function_expression(statement_begin, index)) {
        statement_begin = index;
        saw_expression_start = false;
        return;
    }
    // A statement with a diagnostic is left out of the tree.
    const auto reported = context.diagnostic_count();
    if (context.diagnose_cpp1_declaration(statement_begin, index)) {
        statement_begin = index;
        saw_expression_start = false;
        return;
    }
    // After a call or subscript, `f(1) g;`, the expression is reported as one.
    if (const auto operand = malformed_statement_operand(tokens, statement_begin, index);
        operand && tokens[*operand - 1].text != ")" && tokens[*operand - 1].text != "]") {
        // `while c { } next i++;` writes a loop's next clause after its body.
        const auto misplaced_next = tokens[statement_begin].text == "next" &&
            *operand == statement_begin + 1 && !statements.empty() &&
            statements.back()->is<statement::loop_form>() &&
            statements.back()->kind != statement_kind::do_statement;
        const auto& first = tokens[statement_begin].text;
        if (first == "co_yield" || first == "co_await" || first == "co_return") {
            context.add_diagnostic("coroutine", diagnostic_severity::error,
                                   tokens[statement_begin].span,
                                   "coroutines are not supported in Cpp2 - write a Cpp1 "
                                   "function for '" + first + "'");
            statement_begin = index;
            saw_expression_start = false;
            return;
        }
        const auto keyword = misspelled_keyword(tokens[statement_begin]);
        context.add_diagnostic(
            "invalid-statement-expression", diagnostic_severity::error,
            tokens[statement_begin].span, !keyword.empty()
                ? "invalid statement expression - did you mean '" + std::string{keyword} + "'?"
                : misplaced_next
                ? std::string{"a loop's 'next' clause goes before its body, as in "} +
                      (statements.back()->kind == statement_kind::for_statement
                           ? "'for r next i++ do (x) { ... }'"
                           : "'while i < n next i++ { ... }'")
                : std::string{"invalid statement expression"});
        statement_begin = index;
        saw_expression_start = false;
        return;
    }
    if (context.diagnose_pack_declaration(statement_begin)) {
        statement_begin = index;
        saw_expression_start = false;
        return;
    }
    // A declaration's type reads `<` as a template list, as at namespace scope.
    const auto declares = is_declaration_name(tokens[statement_begin]) &&
        context.token_at(statement_begin + 1).text == ":";
    if (context.diagnose_top_level_comma(
            statement_begin, index > statement_begin && tokens[index - 1].text == ";"
                ? index - 1 : index,
            declares ? angle_rule::declaration : angle_rule::expression)) {
        statement_begin = index;
        saw_expression_start = false;
        return;
    }
    auto kind = statement_kind::expression;
    auto is_failure = false;
    const auto span = tokens[statement_begin].span;
    auto declaration = std::optional<statement::declaration_data>{};
    const auto statement_end = std::min(index, context.token_count());
    auto source = source_text_between(tokens, statement_begin, statement_end, context);
    const auto has_source = !source.empty();
    auto text = context.expression(std::move(source), span.begin);
    if (index - statement_begin >= 2 && tokens[statement_begin].text == "_" &&
        tokens[statement_begin + 1].text == "=") {
        kind = statement_kind::discard_statement;
        text = context.expression(
            statement_text_between(tokens, statement_begin + 2, statement_end, context),
            tokens[statement_begin + 2].span.begin);
    }
    // `throw(e);` in a function declared `throws(E)` returns the error.
    else if (context.current_throw_meaning() != token_cursor::throw_meaning::exception &&
             tokens[statement_begin].text == "throw" && statement_begin + 1 < statement_end &&
             tokens[statement_begin + 1].text == "(") {
        if (context.current_throw_meaning() == token_cursor::throw_meaning::error_in_try) {
            context.add_diagnostic("typed-throws-try", diagnostic_severity::error, span,
                                   "'throw(value)' in a function declared 'throws(E)' returns the error, "
                                   "so the handlers of this 'try' would not catch it - throw it outside "
                                   "the 'try' block, or in a handler");
        }
        kind = statement_kind::return_statement;
        is_failure = true;
        text = context.expression(
            statement_text_between(tokens, statement_begin + 1, statement_end, context),
            tokens[statement_begin + 1].span.begin);
    }
    // `throw;` rethrows the exception being handled.
    else if (tokens[statement_begin].text != "throw" &&
             is_single_operand_expression(tokens, statement_begin, index)) {
        context.add_diagnostic(
            "unused-expression-statement", diagnostic_severity::error, span,
            "unused literal or identifier");
        statement_begin = index;
        saw_expression_start = false;
        return;
    }
    const auto prefix = local_declaration_prefix_at(tokens, statement_begin, index);
    if (index - prefix.name >= 3 && is_declaration_name(tokens[prefix.name]) &&
        (tokens[prefix.name + 1].text == ":" ||
         tokens[prefix.name + 1].text == ":=")) {
        const auto inferred = tokens[prefix.name + 1].text == ":=";
        // A `lazy` object (experiment `lazy`) cannot be a local.
        if (index > prefix.name + 3 && tokens[prefix.name + 2].text == "lazy" &&
            tokens[prefix.name + 2].kind == token_kind::identifier &&
            is_type_start(tokens, prefix.name + 3) && context.experiment_enabled("lazy")) {
            context.add_diagnostic(
                "lazy-scope", diagnostic_severity::error, span,
                "a lazy object must be declared at namespace or type scope");
            statement_begin = index;
            saw_expression_start = false;
            return;
        }
        kind = statement_kind::declaration_statement;
        declaration.emplace();
        declaration->is_static = prefix.is_static;
        // A local has no template parameters, so it cannot be constrained.
        const auto diagnose_local_requires = [&](std::size_t at, bool namespace_alias) {
            context.add_diagnostic(
                namespace_alias ? "namespace-template-parameters" : "requires-without-template",
                diagnostic_severity::error, tokens[at].span,
                namespace_alias
                    ? "a namespace or namespace alias cannot have template parameters or a "
                      "'requires' clause"
                    : "a 'requires' clause on an object or type needs its own template "
                      "parameters, and a template cannot be declared in a function body");
            statement_begin = index;
            saw_expression_start = false;
        };
        // An alias whose `==` is followed by no value, as at namespace scope.
        const auto missing_alias_value = [&](std::size_t value_begin, std::string_view what) {
            auto value_end = index;
            while (value_end > value_begin && tokens[value_end - 1].text == ";") --value_end;
            if (value_end > value_begin) return false;
            context.add_diagnostic(
                "missing-alias-value", diagnostic_severity::error,
                tokens[std::min(value_begin, tokens.size() - 1)].span,
                "expected a " + std::string{what} + " after '=='");
            statement_begin = index;
            saw_expression_start = false;
            return true;
        };
        if (const auto equals = empty_initializer(tokens, statement_begin, index)) {
            context.add_diagnostic(
                "missing-initializer", diagnostic_severity::error, tokens[*equals].span,
                "expected an initializer after '" + tokens[*equals].text + "'");
        }
        if (inferred || (index >= prefix.name + 3 && tokens[prefix.name + 2].text == "=")) {
            // `name :== value` lexes as `:=` `=` and declares a deduced alias.
            const auto is_deduced_alias = inferred && prefix.name + 3 < index &&
                tokens[prefix.name + 2].text == "=";
            if (is_deduced_alias && prefix.is_static) {
                context.add_diagnostic(
                    "static-alias", diagnostic_severity::error, span,
                    "'static' is only allowed on function-local objects, not aliases");
            }
            const auto initializer_begin = inferred
                ? prefix.name + (is_deduced_alias ? 3 : 2) : prefix.name + 3;
            if (is_deduced_alias && missing_alias_value(initializer_begin, "value")) return;
            // `x := i32 = 300` assigns to a type; `x: i32 = 300` was meant.
            if (inferred && initializer_begin + 1 < index &&
                tokens[initializer_begin + 1].text == "=" &&
                is_builtin_type_name(tokens[initializer_begin].text)) {
                context.add_diagnostic(
                    "deduced-declaration-type", diagnostic_severity::error,
                    tokens[prefix.name + 1].span,
                    "':=' deduces the type; write '" + tokens[prefix.name].text + ": " +
                        tokens[initializer_begin].text + " = ...' to declare one");
            }
            if (!is_deduced_alias) context.diagnose_statement_initializer(initializer_begin);
            auto initializer_text =
                statement_text_between(tokens, initializer_begin, index, context);
            text = context.initialization(tokens[prefix.name].text, initializer_text);
            declaration.emplace();
            declaration->name = tokens[prefix.name].text;
            declaration->type = parse_type("auto");
            declaration->initializer = context.expression(std::move(initializer_text),
                                                          tokens[initializer_begin].span.begin);
            declaration->kind = declaration_kind::object;
            declaration->is_alias = is_deduced_alias;
            declaration->is_static = prefix.is_static;
        }
        else if (!inferred && is_function_signature(tokens, prefix.name + 2, index)) {
            const auto& name = tokens[prefix.name].text;
            const auto operator_name = name.starts_with("operator") && name.size() > 8 &&
                name[8] != '_' && std::isalnum(static_cast<unsigned char>(name[8])) == 0;
            context.add_diagnostic(
                "local-function", diagnostic_severity::error, tokens[prefix.name].span,
                operator_name
                    ? "an operator function cannot be declared in a function body - declare '" +
                        name + "' in a namespace or a type"
                    : "a function cannot be declared in a function body - write a local "
                      "initialized with an unnamed function, as in '" + name +
                        " := :(x) = x + 1;'");
            statement_begin = index;
            saw_expression_start = false;
            return;
        }
        else if (const auto close = tokens[prefix.name + 2].text == "<"
                     ? angle_close(tokens, prefix.name + 2, index) : std::nullopt;
                 close && !(*close + 1 < index && tokens[*close + 1].text == "concept")) {
            context.add_diagnostic(
                "local-template", diagnostic_severity::error, tokens[prefix.name + 2].span,
                "a template cannot be declared in a function body");
            statement_begin = index;
            saw_expression_start = false;
            return;
        }
        else if (tokens[prefix.name + 2].text == "@" ||
                 (is_type_kind(tokens, prefix.name + 2) &&
                  tokens[prefix.name + 3].text != "==" &&
                  tokens[prefix.name + 3].text != "requires")) {
            context.add_diagnostic(
                "local-type", diagnostic_severity::error, tokens[prefix.name].span,
                "a type must be in a namespace or type scope - function-local types are "
                "not supported");
            statement_begin = index;
            saw_expression_start = false;
            return;
        }
        else if (tokens[prefix.name + 2].kind == token_kind::keyword &&
                 tokens[prefix.name + 2].text == "namespace" &&
                 tokens[prefix.name + 3].text != "==" &&
                 tokens[prefix.name + 3].text != "requires") {
            context.add_diagnostic(
                "local-namespace", diagnostic_severity::error, tokens[prefix.name + 2].span,
                "a namespace cannot be declared in a function body");
            statement_begin = index;
            saw_expression_start = false;
            return;
        }
        else if (const auto alias = parse_local_alias_prefix(
                     context, tokens, prefix.name, index)) {
            if (alias->requires_clause) {
                diagnose_local_requires(*alias->requires_clause, alias->is_namespace_alias);
                return;
            }
            if (alias->is_concept) {
                context.add_diagnostic(
                    "concept-declaration-scope", diagnostic_severity::error, span,
                    "a concept can only be declared at namespace scope");
                statement_begin = index;
                saw_expression_start = false;
                return;
            }
            if (prefix.is_static) {
                context.add_diagnostic(
                    "static-alias", diagnostic_severity::error, span,
                    "'static' is only allowed on function-local objects, not aliases");
                statement_begin = index;
                saw_expression_start = false;
                return;
            }
            if (!alias->is_namespace_alias &&
                missing_alias_value(alias->value_begin, alias->is_type_alias ? "type" : "value")) {
                return;
            }
            if ((alias->is_type_alias || alias->is_namespace_alias) &&
                tokens[prefix.name].text == "_") {
                context.add_wildcard_name_diagnostic(tokens[prefix.name].span);
            }
            const auto statement_end = index > 0 && tokens[index - 1].text == ";" ?
                index - 1 : index;
            auto value =
                statement_text_between(tokens, alias->value_begin, statement_end, context);
            text = context.initialization(tokens[prefix.name].text, value);
            declaration->name = tokens[prefix.name].text;
            declaration->kind = alias->is_type_alias ? declaration_kind::type
                : alias->is_namespace_alias ? declaration_kind::namespace_node
                : declaration_kind::object;
            declaration->is_alias = true;
            declaration->is_static = prefix.is_static;
            if (alias->is_type_alias || alias->is_namespace_alias) {
                declaration->alias = std::move(value);
                if (alias->is_type_alias) context.check_alias_type(alias->value_begin, statement_end);
                else context.check_namespace_alias(alias->value_begin, statement_end);
            }
            else {
                declaration->initializer = context.expression(
                    std::move(value), tokens[alias->value_begin].span.begin);
            }
            declaration->template_parameters = alias->template_parameters;
            if (alias->type_begin != alias->type_end) {
                declaration->type = context.syntax_type(alias->type_begin, alias->type_end);
            }
        }
        else if (index >= prefix.name + 3 && is_type_start(tokens, prefix.name + 2)) {
            const auto statement_end = index > 0 && tokens[index - 1].text == ";"
                ? index - 1 : index;
            const auto declaration_type_end =
                type_end(tokens, prefix.name + 2, statement_end,
                         context.experiment_enabled("type-operators"));
            if (declaration_type_end <= prefix.name + 2 ||
                declaration_type_end > statement_end) {
                statement_begin = index;
                saw_expression_start = false;
                return;
            }
            declaration->type = context.syntax_type(prefix.name + 2, declaration_type_end);
            context.check_cpp1_auto(declaration->type, tokens[prefix.name].text, ":= value");
            const auto is_alias = declaration_type_end < statement_end &&
                tokens[declaration_type_end].text == "==";
            if (declaration_type_end < statement_end && !is_alias &&
                tokens[declaration_type_end].text != "=") {
                if (tokens[declaration_type_end].kind == token_kind::keyword &&
                    tokens[declaration_type_end].text == "requires") {
                    diagnose_local_requires(declaration_type_end, false);
                    return;
                }
                if (!context.diagnose_function_only(declaration_type_end)) {
                    context.add_diagnostic(
                        "invalid-declaration-initializer", diagnostic_severity::error,
                        tokens[declaration_type_end].span,
                        "typed local declaration must use '=' before its initializer");
                }
                statement_begin = index;
                saw_expression_start = false;
                return;
            }
            if (declaration_type_end + 1 < statement_end &&
                (tokens[declaration_type_end].text == "=" || is_alias)) {
                if (!is_alias) context.diagnose_statement_initializer(declaration_type_end + 1);
                auto initializer = context.source_at(
                    tokens[declaration_type_end + 1].span.begin,
                    tokens[statement_end - 1].span.end);
                while (!initializer.empty() &&
                       (initializer.back() == ';' ||
                        std::isspace(static_cast<unsigned char>(initializer.back())))) {
                    initializer.pop_back();
                }
                text = context.initialization(tokens[prefix.name].text, initializer);
                declaration->name = tokens[prefix.name].text;
                declaration->initializer = context.expression(
                    std::move(initializer), tokens[declaration_type_end + 1].span.begin);
                declaration->kind = declaration_kind::object;
                declaration->is_alias = is_alias;
                declaration->is_static = prefix.is_static;
            }
            else if (declaration_type_end == statement_end) {
                if (declaration->type.kind == type_kind::deduced) {
                    context.add_diagnostic(
                        "deduced-object-initializer", diagnostic_severity::error, span,
                        "an object with a deduced type must have an = initializer");
                }
                text = context.expression(tokens[prefix.name].text + " ;");
                declaration->name = tokens[prefix.name].text;
                declaration->kind = declaration_kind::object;
                declaration->is_static = prefix.is_static;
            }
        }
    }
    if (declaration && declaration->kind == declaration_kind::object &&
        !declaration->is_alias) {
        context.check_anonymous_object(declaration->name, declaration->type,
                                       tokens[prefix.name].span);
    }
    if (has_source && context.diagnostic_count() == reported &&
        !(declaration && declaration->is_alias && !declaration->alias.empty())) {
        const auto discard = kind == statement_kind::discard_statement;
        context.diagnose_juxtaposition(text, statement_begin + (discard ? 2 : is_failure ? 1 : 0), index,
                                       !discard);
    }
    if (has_source && context.diagnostic_count() == reported) {
        auto current = std::make_unique<statement>(kind);
        // A declaration is at its name, after any `static`.
        current->span = kind == statement_kind::declaration_statement
            ? tokens[prefix.name].span : span;
        if (kind == statement_kind::declaration_statement) {
            current->as<statement::declaration_form>() = {std::move(text), std::move(declaration)};
        }
        else {
            current->as<statement::expression_form>().text = std::move(text);
            current->is_failure = is_failure;
        }
        statements.push_back(std::move(current));
    }
    statement_begin = index;
    saw_expression_start = false;
}

// An `if`, `while` or `do` condition is present and, parenthesized or not, is
// not an assignment; returns whether it is.
auto block_parser::check_condition(std::size_t begin, std::size_t end) -> bool {
    if (begin == end) {
        context.add_diagnostic("missing-condition", diagnostic_severity::error,
                               context.token_at(end).span,
                               "expected a condition before '" + context.token_at(end).text + "'");
        return false;
    }
    constexpr auto assignments = std::array<std::string_view, 11>{
        "=", "+=", "-=", "*=", "/=", "%=", "&=", "|=", "^=", "<<=", ">>="};
    while (end - begin > 2 && tokens[begin].text == "(" &&
           detail::bracket_end(tokens, begin, end) == end - 1) {
        ++begin;
        --end;
    }
    // The `=` of an unnamed object `:T = v` is its initializer.
    auto typed_value = false;
    const auto found = context.find_top_level(begin, end, angle_rule::expression,
        [&](std::size_t position) {
            if (tokens[position].text == ":") typed_value = true;
            else if (typed_value && tokens[position].text == "=") {
                typed_value = false;
                return false;
            }
            return std::find(assignments.begin(), assignments.end(), tokens[position].text) !=
                assignments.end();
        });
    if (found < end && !detail::is_close_bracket(tokens[found].text)) {
        context.add_diagnostic("assignment-condition", diagnostic_severity::error,
                               tokens[found].span,
                               "a condition cannot be an assignment; to compare, use '=='");
        return false;
    }
    return true;
}

auto block_parser::parse_using(const token& current) -> step {
    auto using_name = std::string{};
    auto using_end = index;
    auto pack = false;
    const auto using_result = context.using_declaration(using_end, using_name, pack);
    if (using_result == using_parse_result::valid) {
        if (pack) context.diagnose_pack_using(index);
        flush();
        auto current_statement = std::make_unique<statement>(statement_kind::using_declaration);
        current_statement->span.begin = current.span.begin;
        current_statement->span.end = context.token_at(using_end - 1).span.end;
        current_statement->as<statement::using_form>().name = std::move(using_name);
        statements.push_back(std::move(current_statement));
        index = using_end;
        statement_begin = index;
        saw_expression_start = false;
        return step::next;
    }
    if (using_result == using_parse_result::invalid) {
        context.diagnose_invalid_using(index);
        while (index < tokens.size() - 1 && context.token_at(index).text != ";" &&
               context.token_at(index).text != "}") {
            ++index;
        }
        if (context.token_at(index).text == ";") ++index;
        statement_begin = index;
        saw_expression_start = false;
        return step::next;
    }
    return step::unhandled;
}

auto block_parser::parse_loop_or_branch(const token& current, bool is_labeled_loop) -> step {
    if (is_labeled_loop) {
        flush();
        current_label = current.text;
        index += 2;
    }
    const auto open = is_labeled_loop ? context.token_at(index) : current;
    auto current_statement = std::make_unique<statement>(
        open.text == "while" ? statement_kind::while_statement :
        open.text == "do" ? statement_kind::do_statement :
        open.text == "for" ? statement_kind::for_statement : statement_kind::if_statement);
    current_statement->span = current.span;
    auto label = std::exchange(current_label, {});
    auto body = statement_list{};
    auto condition = parsed_expression{};
    auto next = parsed_expression{};
    auto range_parameter = std::optional<parameter>{};
    auto bindings = std::vector<statement::binding>{};
    // Moves the parsed parts into the statement's form and appends it.
    const auto push = [&] {
        if (current_statement->kind == statement_kind::if_statement) {
            auto& form = current_statement->as<statement::if_form>();
            form.condition = std::move(condition);
            form.body = std::move(body);
            form.bindings = std::move(bindings);
        }
        else {
            current_statement->as<statement::loop_form>() = {
                std::move(label), std::move(condition), std::move(next),
                std::move(range_parameter), std::move(body), std::move(bindings)};
        }
        statements.push_back(std::move(current_statement));
    };
    ++index;
    if (current_statement->kind == statement_kind::if_statement &&
        context.token_at(index).text == "constexpr") {
        current_statement->as<statement::if_form>().is_constexpr = true;
        ++index;
    }

    if (current_statement->kind == statement_kind::do_statement) {
        const auto open = context.token_at(index);
        if (open.text != "{") {
            context.add_diagnostic("expected-do-body", diagnostic_severity::error, open.span, "expected '{' after 'do'");
            return step::stop;
        }
        ++index;
        const auto close = context.token_at(index);
    const auto scan = bracket_close(tokens, index - 1, tokens.size() - 1);
        if (!scan) {
            context.add_diagnostic("unterminated-do-body", diagnostic_severity::error, open.span,
                                   unclosed_brace_message(open.span.begin.line));
            return step::stop;
        }
        const auto close_index = *scan;
        current_statement->span.end = tokens[close_index].span.end;
        auto saved_index = index;
        parse_block(body, saved_index, tokens[close_index], depth + 1);
        index = close_index + 1;
        if (context.token_at(index).text == "next") {
            ++index;
            auto next_begin = index;
            skip_condition([&](std::size_t at) {
                return context.token_at(at).text == "while" || context.token_at(at).text == "{";
            });
            if (context.token_at(index).text != "while") {
                context.add_diagnostic("expected-do-next-while", diagnostic_severity::error, context.token_at(index).span, "expected 'while' after do-statement next expression");
                return step::stop;
            }
            if (next_begin == index) diagnose_empty_next(next_begin - 1);
            auto next_text = std::string{};
            auto next_end = next_begin;
            while (next_end < tokens.size() - 1 && context.token_at(next_end).text != "while") {
                ++next_end;
            }
            next_text = context.source_at(
                context.token_at(next_begin).span.begin,
                context.token_at(next_end - 1).span.end);
            next_text += ';';
            next = context.expression(std::move(next_text), context.token_at(next_begin).span.begin);
            check_next(next, next_begin, next_end);
        }
        if (context.token_at(index).text != "while") {
            context.add_diagnostic("expected-do-while", diagnostic_severity::error,
                                   context.token_at(index).span,
                                   "a 'do' loop body must be followed by 'while'");
            return step::stop;
        }
        ++index;
        const auto condition_begin = index;
        skip_condition([&](std::size_t at) {
            const auto& text = context.token_at(at).text;
            return text == "{" || text == "}" || text == ";";
        });
        const auto checked = check_condition(condition_begin, index);
        // A `next` clause after the condition belongs before `while`.
        for (auto at = condition_begin + 1; at < index; ++at) {
            const auto& previous = context.token_at(at - 1);
            if (context.token_at(at).text == "next" &&
                (previous.kind != token_kind::punctuation || previous.text == ")" ||
                 previous.text == "]" || previous.text == "++" || previous.text == "--")) {
                context.add_diagnostic("do-next-after-condition", diagnostic_severity::error,
                                       context.token_at(at).span,
                                       "a 'do' loop's 'next' clause comes before 'while', as "
                                       "'do { ... } next i++ while i < n;'");
                return step::stop;
            }
        }
        if (condition_begin != index) {
            const auto condition_end = index - 1;
            condition = context.expression(context.source_at(
                context.token_at(condition_begin).span.begin, context.token_at(condition_end).span.end),
                context.token_at(condition_begin).span.begin);
            if (checked) context.diagnose_juxtaposition(condition, condition_begin, index);
        }
        if (condition_begin == index) condition = context.expression("true");
        expect_semicolon("'do' loop condition");
    }
    if (current_statement->kind == statement_kind::do_statement) {
        push();
        statement_begin = index;
        saw_expression_start = false;
        return step::next;
    }
    else {
        const auto condition_begin = index;
        if (current_statement->kind == statement_kind::for_statement &&
            diagnose_cpp1_for(index)) {
            return step::next;
        }
        // `next` before the range is a misplaced next clause, unless what
        // follows it continues an operand: `for next do (x)` iterates `next`.
        const auto& after = context.token_at(index + 1);
        if (current_statement->kind == statement_kind::for_statement &&
            context.token_at(index).text == "next" && after.kind != token_kind::punctuation &&
            after.text != "do" && after.text != "next" && after.text != "is" &&
            after.text != "as") {
            context.add_diagnostic(
                "unexpected-for-next-clause", diagnostic_severity::error,
                context.token_at(index).span,
                "'next' must follow the for range"
            );
            ++index;
        }
        // `next` starts a loop's next clause where it follows an operand, a
        // template list's `>` included; elsewhere it is an ordinary name.
        auto template_closes = std::vector<std::size_t>{};
        const auto is_next_clause = [&](std::size_t at) {
            if (context.token_at(at).text != "next" || at == condition_begin ||
                current_statement->kind == statement_kind::if_statement) {
                return false;
            }
            const auto& previous = context.token_at(at - 1);
            return previous.kind != token_kind::punctuation || previous.text == ")" ||
                previous.text == "]" || previous.text == "}" || previous.text == "++" ||
                previous.text == "--" ||
                previous.text == "*" || previous.text == "&" ||
                std::find(template_closes.begin(), template_closes.end(), at - 1) !=
                    template_closes.end();
        };
        skip_condition([&](std::size_t at) {
            const auto& text = context.token_at(at).text;
            if (text == "<") {
                if (const auto close = context.template_list_close(at, tokens.size(), false)) {
                    template_closes.push_back(*close);
                }
            }
            return text == "{" || text == ";" || text == "}" || is_next_clause(at) ||
                text == "do";
        });
        if (const auto& text = context.token_at(index).text; text == ";" || text == "}") {
            if (open.text == "for") {
                return missing_body("expected-for-do",
                                    "a range 'for' must be followed by 'do (parameter)'",
                                    condition_begin);
            }
            return missing_body_braces(open.text == "if" ? "an 'if' branch" : "a 'while' loop",
                                       condition_begin);
        }
        // A range that ends with a parenthesized parameter, `for r (x) {`,
        // is missing the `do` before it.
        if (current_statement->kind == statement_kind::for_statement &&
            context.token_at(index).text != "do" && context.token_at(index).text != "next" &&
            index > condition_begin + 1 && context.token_at(index - 1).text == ")") {
            auto open = index - 1;
            for (auto at = condition_begin; at + 1 < index; ++at) {
                if (context.token_at(at).text == "(" &&
                    bracket_close(tokens, at, index) == index - 1) {
                    open = at;
                    break;
                }
            }
            auto name = open + 1;
            const auto& passing = context.token_at(name).text;
            if (passing == "in" || passing == "copy" || passing == "inout" || passing == "out" ||
                passing == "move" || passing == "forward") {
                ++name;
            }
            if (open > condition_begin && name + 1 < index &&
                is_declaration_name(context.token_at(name)) &&
                (context.token_at(name + 1).text == ")" || context.token_at(name + 1).text == ":")) {
                context.add_diagnostic(
                    "expected-for-do", diagnostic_severity::error, context.token_at(open).span,
                    "a range 'for' must be followed by 'do (parameter)'");
                return step::stop;
            }
        }
        auto checked = true;
        if (current_statement->kind != statement_kind::for_statement) {
            checked = check_condition(condition_begin, index);
        }
        else if (condition_begin == index) {
            context.add_diagnostic("missing-range", diagnostic_severity::error,
                                   context.token_at(index).span, "expected a range after 'for'");
        }
        if (condition_begin != index) {
            const auto range = current_statement->kind == statement_kind::for_statement;
            auto first = condition_begin;
            auto last = index - 1;
            // Parentheses around a parenthesized range group it: `for ((1, 2))`
            // iterates the list `(1, 2)`.
            const auto encloses = [&](std::size_t open, std::size_t close) {
                return context.token_at(open).text == "(" &&
                    bracket_close(tokens, open, close + 1) == close;
            };
            while (range && first + 2 < last && encloses(first, last) &&
                   encloses(first + 1, last - 1)) {
                ++first;
                --last;
            }
            condition = context.expression(context.source_at(
                context.token_at(first).span.begin, context.token_at(last).span.end),
                context.token_at(first).span.begin);
            // A range is a value, possibly a list, and a condition a value; an
            // assignment condition is reported above. An `if constexpr`
            // condition binds nothing.
            const auto binds = !range &&
                !(current_statement->is<statement::if_form>() &&
                  current_statement->as<statement::if_form>().is_constexpr);
            if (range && last == first + 1 && context.token_at(first).text == "(") {
                context.add_diagnostic("empty-list", diagnostic_severity::error,
                                       context.token_at(first).span,
                                       "an empty list '()' has no type here - it is a "
                                       "default value where a list of a known type goes, or "
                                       "an argument of 'f(...)' but not of 'x.f(...)'; write a "
                                       "typed value ':T = ()'");
            }
            else if (checked &&
                     (!range || !context.diagnose_list_range(condition, first, last + 1))) {
                context.diagnose_juxtaposition(condition, first, last + 1, false, range,
                                               binds ? &bindings : nullptr);
            }
        }
        if (context.token_at(index).text == "next") {
            ++index;
            const auto next_begin = index;
            auto next_end = index;
            skip_condition([&](std::size_t at) {
                const auto& text = context.token_at(at).text;
                return text == "{" || text == ";" || text == "}" ||
                    (current_statement->kind == statement_kind::for_statement &&
                     text == "do");
            });
            if (const auto& text = context.token_at(index).text;
                next_begin != index && (text == ";" || text == "}")) {
                if (current_statement->kind == statement_kind::for_statement) {
                    return missing_body("expected-for-do",
                                        "a range 'for' must be followed by 'do (parameter)'",
                                        next_begin);
                }
                return missing_body_braces("a 'while' loop", next_begin);
            }
            if (next_begin == index) diagnose_empty_next(next_begin - 1);
            else {
                next_end = index - 1;
                next = context.expression(context.source_at(
                    context.token_at(next_begin).span.begin,
                    context.token_at(next_end).span.end), context.token_at(next_begin).span.begin);
                check_next(next, next_begin, index);
            }
        }
        if (current_statement->kind == statement_kind::for_statement &&
            context.token_at(index).text != "do") {
            context.add_diagnostic(
                "expected-for-do", diagnostic_severity::error, context.token_at(index).span,
                "a range 'for' must be followed by 'do (parameter)'");
            return step::stop;
        }
        if (current_statement->kind == statement_kind::for_statement) {
            auto next_text = std::move(next);
            ++index;
            const auto parameter_begin = index;
            if (context.token_at(index).text != "(") {
                context.add_diagnostic(
                    "expected-for-parameter", diagnostic_severity::error,
                    context.token_at(index).span, "expected '(' after 'do'");
                return step::stop;
            }
            const auto parameter_close = bracket_close(tokens, index, tokens.size() - 1);
            if (!parameter_close) {
                context.add_diagnostic(
                    "unterminated-for-parameter", diagnostic_severity::error,
                    context.token_at(parameter_begin).span, "expected ')'");
                return step::stop;
            }
            index = *parameter_close;
            auto range_parameter_value = parameter{};
            if (!context.parse_parameter_range(parameter_begin + 1, index,
                                               range_parameter_value)) {
                if (!context.diagnose_type_as_parameter(parameter_begin + 1, index)) {
                    context.add_diagnostic(
                        "invalid-for-parameter", diagnostic_severity::error,
                        context.token_at(parameter_begin).span,
                        "expected a loop parameter name with an optional type");
                }
                return step::stop;
            }
            check_statement_parameter(context, range_parameter_value,
                                      context.token_at(parameter_begin + 1), "loop");
            // A list range `(a, b)` is a `std::initializer_list`, whose elements
            // are const.
            const auto& range_tree = condition.tree();
            if ((range_parameter_value.passing == passing_style::inout ||
                 range_parameter_value.passing == passing_style::move) &&
                range_tree.root.children.size() == 1 &&
                is_list_group(range_tree.tokens, range_tree.root.children.front())) {
                context.add_diagnostic(
                    "list-range-passing", diagnostic_severity::error,
                    context.token_at(parameter_begin + 1).span,
                    "the elements of a list range are const, so a loop parameter over them "
                    "cannot be 'inout' or 'move' - write 'in' or 'copy'");
            }
            range_parameter = std::move(range_parameter_value);
            next = std::move(next_text);
            ++index;
            // `for r do (x) next i++ { }` writes the next clause after `do (x)`.
            if (context.token_at(index).text == "next" &&
                context.token_at(index + 1).kind == token_kind::identifier) {
                context.add_diagnostic(
                    "invalid-statement-expression", diagnostic_severity::error,
                    context.token_at(index).span,
                    "a range 'for' loop's 'next' clause goes before 'do', as in "
                    "'for r next i++ do (x) { ... }'");
                ++index;
                skip_condition([&](std::size_t at) {
                    const auto& text = context.token_at(at).text;
                    return text == "{" || text == ";" || text == "}";
                });
                if (context.token_at(index).text != "{") return step::stop;
            }
            if (context.token_at(index).text != "{") {
                auto body_index = index;
                const auto reported = context.diagnostic_count();
                parse_block(body, body_index, terminating_token,
                            depth + 1, true);
                if (body_index == index && context.diagnostic_count() == reported) {
                    context.add_diagnostic(
                        "expected-body", diagnostic_severity::error,
                        context.token_at(index).span,
                        "expected a statement after the loop parameter");
                    return step::stop;
                }
                index = body_index;
                push();
                statement_begin = index;
                saw_expression_start = false;
                return step::next;
            }
        }
        if (index >= tokens.size() - 1) {
            context.add_diagnostic("expected-body", diagnostic_severity::error, current.span, "expected block body");
            return step::stop;
        }
    }

    const auto body_open = context.token_at(index);
    if (body_open.text != "{") {
        context.add_diagnostic("expected-block-body", diagnostic_severity::error, body_open.span, "expected '{' after loop or branch condition");
        return step::stop;
    }
    ++index;
    const auto scan = bracket_close(tokens, index - 1, tokens.size() - 1);
    if (!scan) {
        context.add_diagnostic("unterminated-block", diagnostic_severity::error, open.span,
                               unclosed_brace_message(open.span.begin.line));
        return step::stop;
    }
    const auto close_index = *scan;
    const auto close = context.token_at(close_index);
    auto returned_index = index;
    parse_block(body, returned_index, close, depth + 1);
    index = close_index + 1;
    push();
    statement_begin = index;
    saw_expression_start = false;
    return step::next;
}

auto block_parser::parse_else(const token& current) -> step {
    // The innermost `if` of the preceding else-if chain still lacking an else.
    auto find_else_parent = [&]() -> std::optional<statement::if_form*> {
        if (statements.empty() || !statements.back()->is<statement::if_form>()) {
            return std::nullopt;
        }
        auto* parent = statements.back().get() == chain_top
            ? chain_end : &statements.back()->as<statement::if_form>();
        while (parent->has_else) {
            auto* nested = parent->else_body.size() == 1
                ? std::get_if<statement::if_form>(&parent->else_body.back()->form) : nullptr;
            if (nested == nullptr || !nested->is_else_if) return std::nullopt;
            parent = nested;
        }
        return parent;
    };
    auto else_parent = find_else_parent();
    if (!else_parent) {
        context.add_diagnostic(
            "else-without-if", diagnostic_severity::error, current.span,
            "'else' must follow an 'if' block"
        );
        ++index;
        return step::next;
    }
    ++index;
    auto else_if = std::unique_ptr<statement>{};
    if (context.token_at(index).kind == token_kind::keyword &&
        context.token_at(index).text == "if") {
        else_if = std::make_unique<statement>(statement_kind::if_statement);
        else_if->span = context.token_at(index).span;
        else_if->as<statement::if_form>().is_else_if = true;
        ++index;
        if (context.token_at(index).text == "constexpr") {
            else_if->as<statement::if_form>().is_constexpr = true;
            ++index;
        }
        const auto condition_begin = index;
        skip_condition([&](std::size_t at) {
            const auto& text = context.token_at(at).text;
            return text == "{" || text == ";" || text == "}";
        });
        if (context.token_at(index).text != "{") {
            return missing_body_braces("an 'if' branch", condition_begin);
        }
        const auto checked = check_condition(condition_begin, index);
        if (condition_begin != index) {
            const auto condition_end = index - 1;
            else_if->as<statement::if_form>().condition = context.expression(context.source_at(
                context.token_at(condition_begin).span.begin,
                context.token_at(condition_end).span.end), context.token_at(condition_begin).span.begin);
            if (checked) {
                context.diagnose_juxtaposition(else_if->as<statement::if_form>().condition,
                                               condition_begin, index, false, false,
                                               else_if->as<statement::if_form>().is_constexpr
                                                   ? nullptr
                                                   : &else_if->as<statement::if_form>().bindings);
            }
        }
    }
    if (context.token_at(index).text != "{") return missing_body_braces("an 'else' branch", index);
    ++index;
    const auto scan = bracket_close(tokens, index - 1, tokens.size() - 1);
    if (!scan) {
        context.add_diagnostic(
            "unterminated-else-body", diagnostic_severity::error, current.span,
            unclosed_brace_message(context.token_at(index - 1).span.begin.line)
        );
        return step::stop;
    }
    const auto close_index = *scan;
    const auto close = context.token_at(close_index);
    auto returned_index = index;
    (*else_parent)->has_else = true;
    chain_top = statements.back().get();
    chain_end = *else_parent;
    if (else_if) {
        parse_block(else_if->as<statement::if_form>().body, returned_index, close, depth + 1);
        (*else_parent)->else_body.push_back(std::move(else_if));
    }
    else {
        parse_block((*else_parent)->else_body, returned_index, close, depth + 1);
    }
    index = close_index + 1;
    statement_begin = index;
    saw_expression_start = false;
    return step::next;
}

// `break` or `continue`, an optional loop label, then `;`.
auto block_parser::parse_jump(const token& current) -> step {
    auto current_statement = std::make_unique<statement>(current.text == "break"
        ? statement_kind::break_statement
        : statement_kind::continue_statement);
    current_statement->span = current.span;
    ++index;
    if (is_declaration_name(context.token_at(index))) {
        current_statement->as<statement::jump_form>().label = context.token_at(index).text;
        ++index;
    }
    expect_semicolon("'" + current.text + "' statement");
    statements.push_back(std::move(current_statement));
    statement_begin = index;
    saw_expression_start = false;
    return step::next;
}

// Reports the body of `what` that is not enclosed in braces: the statement
// after the condition that begins at `condition_begin` and ends at the `;`
// or `}` at `index`, which the parse moves past.
auto block_parser::missing_body_braces(std::string_view what, std::size_t condition_begin)
    -> step {
    return missing_body("unbraced-body", std::string{what} + " body must be enclosed with { }",
                        condition_begin);
}

// Reports `message` at the statement after the condition or clause that
// begins at `condition_begin` and ends at the `;` or `}` at `index`, which the
// parse moves past.
// Reports a Cpp1 `for (init; condition; step)` or `for (x : range)` at
// `open`, with its Cpp2 spelling, and skips it and its body. A `:` there
// follows the declared name or bindings, where a typed value's or function
// expression's `:` begins an operand.
auto block_parser::diagnose_cpp1_for(std::size_t open) -> bool {
    // `for x in range { ... }`.
    if (is_declaration_name(context.token_at(open)) && context.token_at(open + 1).text == "in") {
        const auto body = context.find_top_level(open + 2, tokens.size() - 1,
            angle_rule::expression, [&](std::size_t at) {
                return tokens[at].text == "{" || tokens[at].text == ";" ||
                    tokens[at].text == "}";
            });
        if (context.token_at(body).text != "{" || body == open + 2) return false;
        context.add_diagnostic("cpp1-for", diagnostic_severity::error, tokens[open].span,
            "a range 'for' is written 'for " + context.syntax_text(open + 2, body) + " do (" +
                tokens[open].text + ") { ... }'");
        const auto close = bracket_close(tokens, body, tokens.size() - 1);
        index = close ? *close + 1 : tokens.size() - 1;
        statement_begin = index;
        saw_expression_start = false;
        return true;
    }
    if (context.token_at(open).text != "(") return false;
    const auto close = bracket_close(tokens, open, tokens.size() - 1);
    if (!close) return false;
    const auto found = context.find_top_level(open + 1, *close, angle_rule::expression,
        [&](std::size_t at) {
            return tokens[at].text == ";" ||
                (tokens[at].text == ":" && (tokens[at - 1].kind == token_kind::identifier ||
                                            tokens[at - 1].text == "]"));
        });
    if (found == *close) return false;
    const auto range = context.syntax_text(found + 1, *close);
    context.add_diagnostic(
        "cpp1-for", diagnostic_severity::error, tokens[open].span,
        tokens[found].text == ";"
            ? std::string{"a Cpp1 'for (init; condition; step)' loop is written with a "
                          "statement parameter and a 'next' clause, as "
                          "'(copy i := 0) while i < n next i++ { ... }'"}
            : "a range 'for' is written 'for " + (range.empty() ? "/* range */" : range) +
                  " do (" + (tokens[found - 1].text == "]" ? "x" : tokens[found - 1].text) +
                  ") { ... }'");
    index = *close + 1;
    if (context.token_at(index).text == "{") {
        const auto body = bracket_close(tokens, index, tokens.size() - 1);
        index = body ? *body + 1 : tokens.size() - 1;
    }
    statement_begin = index;
    saw_expression_start = false;
    return true;
}

auto block_parser::missing_body(std::string_view code, const std::string& message,
                                std::size_t condition_begin) -> step {
    const auto body = condition_begin == index ? index
                                               : context.expression_end(condition_begin, index);
    context.add_diagnostic(code, diagnostic_severity::error,
                           context.token_at(body).span, message);
    if (context.token_at(index).text == ";") ++index;
    statement_begin = index;
    saw_expression_start = false;
    return step::next;
}

// Moves past the `;` ending a statement, or reports it missing and skips to
// the next `;` in the block.
auto block_parser::expect_semicolon(std::string_view what) -> void {
    if (context.token_at(index).text == ";") {
        ++index;
        return;
    }
    const auto& found = context.token_at(index);
    context.add_diagnostic("missing-semicolon", diagnostic_severity::error,
                           found.text == "}" || found.kind == token_kind::end_of_file
                               ? context.token_at(index - 1).span : found.span,
                           "expected ';' at the end of the " + std::string{what});
    index = context.find_top_level(index, tokens.size() - 1, angle_rule::expression,
        [&](std::size_t position) {
            return is_terminator(tokens[position]) || tokens[position].text == ";";
        });
    if (context.token_at(index).text == ";") ++index;
}

auto block_parser::parse_return(const token& current) -> step {
    auto return_text = std::string{};
    auto current_statement = std::make_unique<statement>(statement_kind::return_statement);
    current_statement->span = current.span;
    ++index;
    // `return :T = value;` returns a typed temporary.
    const auto typed_temporary = context.token_at(index).text == ":" &&
        is_type_start(tokens, index + 1);
    // A function expression that extraction left in place is incomplete.
    const auto function_expression = context.token_at(index).text == ":" &&
        (context.token_at(index + 1).text == "(" || context.token_at(index + 1).text == "<");
    if ((context.token_at(index).text == ":" && !typed_temporary && !function_expression) ||
        context.token_at(index).text == ":=" || context.token_at(index).text == "=") {
        context.add_diagnostic(
            "invalid-return-expression", diagnostic_severity::error,
            context.token_at(index).span, "expected an expression after 'return'");
    }
    // Brackets within the value, as in `return inspect x -> T { ... };`, are nested.
    auto unclosed = std::optional<std::size_t>{};
    index = context.find_top_level(index, tokens.size() - 1, angle_rule::expression,
        [&](std::size_t position) {
            return is_terminator(tokens[position]) || tokens[position].text == ";";
        },
        [&](std::size_t open) { if (!unclosed) unclosed = open; });
    if (unclosed && tokens[*unclosed].text != "{") {
        const auto parenthesis = tokens[*unclosed].text == "(";
        context.add_diagnostic(
            parenthesis ? "unmatched-open-parenthesis" : "unmatched-open-bracket",
            diagnostic_severity::error, tokens[*unclosed].span,
            parenthesis ? "expected ')'" : "expected ']'");
        index = unclosed_end(tokens, *unclosed, index);
        if (context.token_at(index).text == ";") ++index;
        statement_begin = index;
        saw_expression_start = false;
        return step::next;
    }
    auto return_begin = statement_begin + 1;
    auto return_end = index;
    expect_semicolon("'return' statement");
    // A deduced `return (x);` returns `x`: the parentheses do not make it a reference.
    if (context.deduced_return()) context.strip_grouping(return_begin, return_end);
    if (return_end > return_begin) {
        return_text = context.source_at(tokens[return_begin].span.begin,
                                        tokens[return_end - 1].span.end);
    }
    current_statement->as<statement::expression_form>().text = context.expression(
        std::move(return_text), tokens[std::min(return_begin, tokens.size() - 1)].span.begin);
    context.diagnose_juxtaposition(current_statement->as<statement::expression_form>().text,
                                   return_begin, return_end, false, true);
    statements.push_back(std::move(current_statement));
    statement_begin = index;
    saw_expression_start = false;
    return step::next;
}

auto block_parser::parse_try(const token& current) -> step {
    auto current_statement = std::make_unique<statement>(statement_kind::try_statement);
    current_statement->span = current.span;
    auto& form = current_statement->as<statement::block_form>();
    ++index;

    const auto try_open = context.token_at(index);
    if (try_open.text != "{") {
        context.add_diagnostic(
            "expected-try-body", diagnostic_severity::error, try_open.span,
            "'try' must be followed by a block enclosed in braces");
        return step::stop;
    }
    const auto try_scan = bracket_close(tokens, index, tokens.size() - 1);
    if (!try_scan) {
        context.add_diagnostic(
            "unterminated-try-body", diagnostic_severity::error, try_open.span,
            unclosed_brace_message(try_open.span.begin.line));
        return step::stop;
    }
    auto try_index = index + 1;
    const auto meaning = context.current_throw_meaning();
    if (meaning == token_cursor::throw_meaning::error) {
        context.set_throw_meaning(token_cursor::throw_meaning::error_in_try);
    }
    parse_block(form.body, try_index, context.token_at(*try_scan),
                depth + 1);
    context.set_throw_meaning(meaning);
    index = *try_scan + 1;

    if (context.token_at(index).kind != token_kind::keyword ||
        context.token_at(index).text != "catch") {
        context.add_diagnostic(
            "missing-catch-handler", diagnostic_severity::error,
            context.token_at(index).span,
            "a 'try' block must be followed by at least one 'catch' handler");
        statements.push_back(std::move(current_statement));
        statement_begin = index;
        saw_expression_start = false;
        return step::next;
    }

    const auto catch_span = context.token_at(index).span;
    auto handler_failed = false;
    while (context.token_at(index).kind == token_kind::keyword &&
           context.token_at(index).text == "catch") {
        ++index;
        const auto parameter_open = context.token_at(index);
        if (parameter_open.text != "(") {
            context.add_diagnostic(
                "expected-catch-parameters", diagnostic_severity::error,
                parameter_open.span,
                "'catch' must be followed by a parenthesized parameter declaration");
            handler_failed = true;
            return step::stop;
        }
        const auto parameter_close = bracket_close(tokens, index, tokens.size() - 1);
        if (!parameter_close) {
            context.add_diagnostic(
                "unterminated-catch-parameters", diagnostic_severity::error,
                parameter_open.span, "expected ')'");
            handler_failed = true;
            return step::stop;
        }
        auto caught = parameter{};
        const auto reported = context.diagnostic_count();
        if (!context.parse_parameter_range(index + 1, *parameter_close, caught) ||
            caught.name == "this" || caught.name == "that") {
            // `catch (...)` catches all as `catch (_)`.
            const auto ellipsis = *parameter_close == index + 2 &&
                context.token_at(index + 1).text == "...";
            if (ellipsis || context.diagnostic_count() != reported ||
                !context.diagnose_cpp1_declaration(index + 1, *parameter_close, true)) {
                context.add_diagnostic(
                    "invalid-catch-parameter", diagnostic_severity::error,
                    parameter_open.span,
                    ellipsis ? "a catch-all is written 'catch (_)'"
                             : "expected a parameter declaration in 'catch(...)'");
            }
            handler_failed = true;
            return step::stop;
        }
        if (caught.name != "_" && caught.type.is_wildcard()) {
            context.add_diagnostic(
                "catch-parameter-requires-type", diagnostic_severity::error,
                parameter_open.span,
                "a named catch parameter requires a type; use 'catch(_)' to catch all");
            handler_failed = true;
            return step::stop;
        }
        check_statement_parameter(context, caught, context.token_at(index + 1), "catch");
        index = *parameter_close + 1;
        const auto body_open = context.token_at(index);
        if (body_open.text != "{") {
            context.add_diagnostic(
                "expected-catch-body", diagnostic_severity::error, body_open.span,
                "'catch(...)' must be followed by a block enclosed in braces");
            handler_failed = true;
            return step::stop;
        }
        const auto body_scan = bracket_close(tokens, index, tokens.size() - 1);
        if (!body_scan) {
            context.add_diagnostic(
                "unterminated-catch-body", diagnostic_severity::error, body_open.span,
                unclosed_brace_message(body_open.span.begin.line));
            handler_failed = true;
            return step::stop;
        }
        auto handler = statement::handler{};
        handler.caught = std::move(caught);
        auto handler_index = index + 1;
        parse_block(handler.body, handler_index, context.token_at(*body_scan),
                    depth + 1);
        form.handlers.push_back(std::move(handler));
        index = *body_scan + 1;
        current_statement->span.end = context.token_at(index - 1).span.end;
    }
    if (form.handlers.empty() && !handler_failed) {
        context.add_diagnostic(
            "missing-catch-handler", diagnostic_severity::error, catch_span,
            "a 'try' block must have at least one valid 'catch' handler");
    }
    statements.push_back(std::move(current_statement));
    statement_begin = index;
    saw_expression_start = false;
    return step::next;
}

auto block_parser::parse_compound(const token& current, statement_kind kind) -> step {
    const auto open = current;
    flush();
    ++index;
    const auto scan = bracket_close(tokens, index - 1, tokens.size() - 1);
    if (!scan) {
        context.add_diagnostic(
            "unterminated-block", diagnostic_severity::error, open.span,
            unclosed_brace_message(open.span.begin.line));
        return step::stop;
    }
    const auto close_index = *scan;
    const auto close = context.token_at(close_index);
    auto current_statement = std::make_unique<statement>(kind);
    current_statement->span.begin = open.span.begin;
    current_statement->span.end = close.span.end;
    auto saved_index = index;
    parse_block(current_statement->as<statement::block_form>().body, saved_index, close,
                depth + 1);
    index = close_index + 1;
    statements.push_back(std::move(current_statement));
    statement_begin = index;
    return step::next;
}

// `defer { ... }` or `defer statement;` (experiment `defer`): the body runs
// when the enclosing block exits.
auto block_parser::parse_defer(const token& current) -> step {
    const auto& next = context.token_at(index + 1);
    if (next.text == ":" || next.text == ":=") {
        context.add_diagnostic("defer-name", diagnostic_severity::error, current.span,
                               "'defer' begins a defer statement while the defer experiment "
                               "is enabled, so it cannot be declared");
        while (index < tokens.size() - 1 && context.token_at(index).text != ";" &&
               context.token_at(index).text != "}") {
            ++index;
        }
        if (context.token_at(index).text == ";") ++index;
        statement_begin = index;
        saw_expression_start = false;
        return step::next;
    }
    auto current_statement = std::make_unique<statement>(statement_kind::defer_statement);
    current_statement->span.begin = current.span.begin;
    auto& form = current_statement->as<statement::block_form>();
    ++index;
    if (next.text == "{") {
        const auto scan = bracket_close(tokens, index, tokens.size() - 1);
        if (!scan) {
            context.add_diagnostic("unterminated-block", diagnostic_severity::error, next.span,
                                   unclosed_brace_message(next.span.begin.line));
            return step::stop;
        }
        auto body_index = index + 1;
        parse_block(form.body, body_index, tokens[*scan], depth + 1);
        index = *scan + 1;
    }
    else {
        if (next.text != ";") parse_block(form.body, index, terminating_token, depth + 1, true);
        if (form.body.empty()) {
            context.add_diagnostic("expected-body", diagnostic_severity::error, next.span,
                                   "expected a statement after 'defer'");
            if (next.text != ";") return step::stop;
            statement_begin = ++index;
            return step::next;
        }
    }
    current_statement->span.end = context.token_at(index - 1).span.end;
    if (const auto* jump = escaping_jump(form.body, {})) {
        context.add_diagnostic("defer-control-flow", diagnostic_severity::error, jump->span,
                               "a defer body cannot return, break or continue out of the "
                               "deferred statement");
    }
    statements.push_back(std::move(current_statement));
    statement_begin = index;
    saw_expression_start = false;
    return step::next;
}

// `unsafe { ... }`: a block whose runtime checks are
// not emitted.
auto block_parser::parse_unsafe(const token& current) -> step {
    flush();
    ++index;
    statement_begin = index;
    if (const auto close = bracket_close(tokens, index, tokens.size() - 1)) {
        context.add_unsafe_block({current.span.begin, context.token_at(*close).span.end});
    }
    const auto result = parse_compound(context.token_at(index), statement_kind::unsafe_block);
    if (result == step::next) statements.back()->span.begin = current.span.begin;
    return result;
}

// `(copy x := value, inout y := other) statement`. Each parameter is
// `[passing] name := value` or `[passing] name: type = value`; anything else is
// left to the expression statement parser.
auto block_parser::parse_statement_parameters(const token& current) -> step {
    const auto scan = bracket_close(tokens, index, tokens.size() - 1);
    if (!scan) return step::unhandled;
    const auto close = *scan;
    // A `(...)` that a block or loop follows cannot be an expression.
    const auto& after = context.token_at(close + 1);
    const auto before_statement = after.text == "{" ||
        (after.kind == token_kind::keyword &&
         (after.text == "while" || after.text == "do" || after.text == "for")) ||
        (after.kind == token_kind::identifier && context.token_at(close + 2).text == ":" &&
         (context.token_at(close + 3).text == "while" ||
          context.token_at(close + 3).text == "do" || context.token_at(close + 3).text == "for"));
    auto parameters = std::vector<initialized_parameter>{};
    auto position = index + 1;
    while (position < close) {
        const auto head = position;
        if (context.parameter_passing_style(tokens[position])) ++position;
        if (position + 1 < close && tokens[position].kind == token_kind::keyword &&
            (tokens[position].text == "this" || tokens[position].text == "that") &&
            (tokens[position + 1].text == ":" || tokens[position + 1].text == ":=")) {
            context.add_diagnostic("statement-parameter-declaration",
                                   diagnostic_severity::error, tokens[position].span,
                                   "a statement parameter cannot be named '" +
                                       tokens[position].text + "'");
            return step::unhandled;
        }
        if (position >= close || !is_declaration_name(tokens[position])) return step::unhandled;
        // A pack, `xs...`, is diagnosed by check_statement_parameter.
        const auto name_end = position + 1 < close && tokens[position + 1].text == "..."
            ? position + 2 : position + 1;
        const auto separator = name_end < close ? tokens[name_end].text : ")";
        if ((separator == "," || separator == ")") && before_statement) {
            auto value = parameter{};
            if (!context.parse_parameter_range(head, name_end, value)) return step::unhandled;
            context.add_diagnostic("statement-parameter-initializer",
                                   diagnostic_severity::error, value.name_span,
                                   "a statement parameter requires an initializer");
            parameters.push_back({std::move(value), {}});
            position = name_end + 1;
            continue;
        }
        // Only `out`, `move` and `forward` mark an argument, so `(copy i = 0)`
        // is a statement parameter missing its `:`.
        if (separator == "=" && position != head && tokens[head].text != "out" &&
            tokens[head].text != "move" && tokens[head].text != "forward") {
            context.add_diagnostic("statement-parameter-declaration",
                                   diagnostic_severity::error, tokens[name_end].span,
                                   "a statement parameter is declared 'name := value' or "
                                   "'name: type = value'");
        }
        else if (separator != ":" && separator != ":=") {
            return step::unhandled;
        }
        // The type, for `name: type =`, ends at the top-level `=`.
        auto equals = name_end;
        if (separator == ":") {
            equals = context.find_top_level(name_end + 1, close, angle_rule::type,
                [&](std::size_t at) {
                    const auto& value = tokens[at].text;
                    return value == "=" || value == "==" || value == ",";
                });
            // `name: type` cannot begin an expression, so this is a statement
            // parameter missing its initializer.
            if (equals >= close || (tokens[equals].text != "=" && tokens[equals].text != "==")) {
                auto value = parameter{};
                if (!context.parse_parameter_range(head, equals, value)) return step::unhandled;
                context.add_diagnostic("statement-parameter-initializer",
                                       diagnostic_severity::error, value.name_span,
                                       "a statement parameter requires an initializer");
                parameters.push_back({std::move(value), {}});
                position = equals < close ? equals + 1 : equals;
                continue;
            }
        }
        // `name :== value` lexes as `:=` `=`.
        if (separator == ":=" && equals + 1 < close && tokens[equals + 1].text == "=") ++equals;
        if (tokens[equals].text == "==" || (separator == ":=" && equals != name_end)) {
            context.add_diagnostic("statement-parameter-declaration",
                                   diagnostic_severity::error, tokens[name_end].span,
                                   "a statement parameter is an object, declared 'name := value' "
                                   "or 'name: type = value', not an alias with '=='");
        }
        const auto end = context.find_top_level(equals + 1, close, angle_rule::expression,
            [&](std::size_t at) { return tokens[at].text == ","; });
        if (end == equals + 1) return step::unhandled;
        auto value = parameter{};
        if (!context.parse_parameter_range(head, separator == ":" ? equals : name_end, value)) {
            return step::unhandled;
        }
        context.check_anonymous_object(value.name, value.type, value.name_span);
        check_statement_parameter(context, value, context.token_at(head), "statement");
        auto initializer = context.expression(context.source_at(
            tokens[equals + 1].span.begin, tokens[end - 1].span.end),
            tokens[equals + 1].span.begin);
        if (!context.diagnose_block_initializer(equals + 1, value.name_span)) {
            context.diagnose_juxtaposition(initializer, equals + 1, end, false, true);
        }
        parameters.push_back({std::move(value), std::move(initializer)});
        position = end < close ? end + 1 : end;
    }
    if (parameters.empty() && !(close == index + 1 && before_statement)) return step::unhandled;

    auto current_statement = std::make_unique<statement>(statement_kind::block);
    current_statement->span = current.span;
    auto& form = current_statement->as<statement::block_form>();
    form.parameters = std::move(parameters);
    auto body_index = close + 1;
    parse_block(form.body, body_index, terminating_token, depth + 1, true);
    if (form.body.empty()) {
        context.add_diagnostic("expected-body", diagnostic_severity::error,
                               context.token_at(close + 1).span,
                               "expected a statement after the statement parameters");
        return step::stop;
    }
    // `(copy i := 0) (copy j := 2) while ...`: one statement takes one list.
    const auto& first = *form.body.front();
    const auto& second = context.token_at(close + 1).span.begin;
    if (!form.parameters.empty() && first.kind == statement_kind::block &&
        first.span.begin.line == second.line && first.span.begin.column == second.column &&
        !first.as<statement::block_form>().parameters.empty()) {
        const auto next = bracket_close(tokens, close + 1, tokens.size() - 1);
        context.add_diagnostic("statement-parameter-declaration", diagnostic_severity::error,
            context.token_at(close + 1).span,
            "a statement takes one list of statement parameters - write one list: '(" +
                context.syntax_text(index + 1, close) + ", " +
                context.syntax_text(close + 2, next ? *next : close + 2) + ")'");
    }
    index = body_index;
    current_statement->span.end = context.token_at(index - 1).span.end;
    statements.push_back(std::move(current_statement));
    statement_begin = index;
    saw_expression_start = false;
    return step::next;
}

// `(a, b) := initializer;` with the `destructuring` experiment, which is named
// when it is not enabled. Anything that is not a name list followed by `:=`
// or `:` is left to the expression parser.
auto block_parser::parse_destructuring(const token& current) -> step {
    const auto close = destructuring_names_end(tokens, index);
    if (!close) return step::unhandled;
    const auto separator = *close + 1;
    const auto end = tokens.size() - 1;
    const auto semicolon = context.find_top_level(separator + 1, end, angle_rule::expression,
        [&](std::size_t position) {
            return tokens[position].text == ";" || tokens[position].text == "}" ||
                is_terminator(tokens[position]);
        });
    // The statement ends at its `;`, else before the `}` or terminator found.
    const auto last = semicolon < end && tokens[semicolon].text == ";" ? semicolon : semicolon - 1;
    const auto finish = [&] {
        index = last + 1;
        statement_begin = index;
        saw_expression_start = false;
        return step::next;
    };
    if (!context.experiment_enabled("destructuring")) {
        context.add_diagnostic("experiment-form", diagnostic_severity::error, current.span,
                               experiment_message("(a, b) := value", "a declaration",
                                                  "destructuring"));
        return finish();
    }
    if (tokens[separator].text == ":") {
        context.add_diagnostic("destructuring-type", diagnostic_severity::error,
                               tokens[separator].span,
                               "a destructuring declaration deduces its types - write ':='");
        return finish();
    }
    auto current_statement = std::make_unique<statement>(statement_kind::destructuring_statement);
    auto& form = current_statement->as<statement::destructuring_form>();
    for (auto position = index + 1; position < *close; position += 2) {
        const auto& name = tokens[position];
        const auto duplicate = name.text != "_" &&
            std::any_of(form.bindings.begin(), form.bindings.end(),
                        [&](const auto& binding) { return binding.name == name.text; });
        if (duplicate) {
            context.add_diagnostic("destructuring-duplicate-name", diagnostic_severity::error,
                                   name.span,
                                   "'" + name.text + "' is bound twice in a destructuring declaration");
        }
        form.bindings.push_back({name.text, name.span, invalid_symbol});
    }
    if (form.bindings.size() < 2) {
        context.add_diagnostic("destructuring-arity", diagnostic_severity::error, current.span,
                               "a destructuring declaration needs at least two names");
    }
    const auto initializer_begin = separator + 1;
    if (initializer_begin >= semicolon) {
        context.add_diagnostic("missing-initializer", diagnostic_severity::error,
                               tokens[separator].span, "expected an initializer after ':='");
        return finish();
    }
    // `(1, 2)` is a list, not one tuple-like value.
    const auto list_close = tokens[initializer_begin].text == "("
        ? bracket_close(tokens, initializer_begin, semicolon) : std::nullopt;
    if (list_close && *list_close + 1 == semicolon &&
        context.find_top_level(initializer_begin + 1, *list_close, angle_rule::expression,
            [&](std::size_t position) { return tokens[position].text == ","; }) < *list_close) {
        context.add_diagnostic("destructuring-initializer", diagnostic_severity::error,
                               tokens[initializer_begin].span,
                               "a destructuring initializer is one tuple-like value - write "
                               "std::tuple(...) for a list");
        return finish();
    }
    if (context.diagnose_incomplete_function_expression(initializer_begin, semicolon)) {
        return finish();
    }
    form.initializer =
        context.expression(source_text_between(tokens, initializer_begin, semicolon, context),
                           tokens[initializer_begin].span.begin);
    if (context.diagnose_juxtaposition(form.initializer, initializer_begin, semicolon)) {
        return finish();
    }
    current_statement->span = {current.span.begin, tokens[last].span.end};
    statements.push_back(std::move(current_statement));
    return finish();
}

// Experiment `let-else`: `name := value as T else { ... }`, and with
// `destructuring`, `(a, b) := value as T else { ... }`. The declaration
// before `else` is parsed as a statement of its own; no `;` follows the
// block, as after any statement that ends in a block. Without the
// experiment, the form with an `as` before the `else` names it.
auto block_parser::parse_let_else(const token& current) -> step {
    auto separator = index + 1;
    if (current.text == "(") {
        const auto close = destructuring_names_end(tokens, index);
        if (!close || !context.experiment_enabled("destructuring")) return step::unhandled;
        separator = *close + 1;
    }
    else if (!is_declaration_name(current)) {
        return step::unhandled;
    }
    const auto end = tokens.size() - 1;
    if (separator >= end || (tokens[separator].text != ":=" && tokens[separator].text != ":")) {
        return step::unhandled;
    }
    const auto keyword = context.find_top_level(separator + 1, end, angle_rule::expression,
        [&](std::size_t position) {
            return tokens[position].text == ";" || tokens[position].text == "}" ||
                is_terminator(tokens[position]) ||
                (tokens[position].kind == token_kind::keyword && tokens[position].text == "else");
        });
    if (keyword >= end || is_terminator(tokens[keyword]) || tokens[keyword].text != "else" ||
        tokens[keyword + 1].text != "{") {
        return step::unhandled;
    }
    const auto close = bracket_close(tokens, keyword + 1, end);
    if (!close) return step::unhandled;
    if (!context.experiment_enabled("let-else")) {
        if (context.find_top_level(separator + 1, keyword, angle_rule::expression,
                [&](std::size_t position) { return tokens[position].text == "as"; }) == keyword) {
            return step::unhandled;
        }
        context.add_diagnostic("experiment-form", diagnostic_severity::error,
                               tokens[keyword].span,
                               experiment_message("name := value as T else { ... }",
                                                  "a declaration", "let-else"));
        index = *close + 1;
        statement_begin = index;
        saw_expression_start = false;
        return step::next;
    }
    if (tokens[separator].text == ":") {
        context.add_diagnostic("let-else-initializer", diagnostic_severity::error,
                               tokens[separator].span,
                               "a let-else declares with ':=', as in 'name := value as T else "
                               "{ ... }'");
        index = *close + 1;
        statement_begin = index;
        saw_expression_start = false;
        return step::next;
    }
    const auto count = statements.size();
    auto position = index;
    block_parser{context, tokens, statements, position, tokens[keyword], depth}
        .parse_statement(current);
    auto else_body = statement_list{};
    auto body_index = keyword + 2;
    parse_block(else_body, body_index, tokens[*close], depth + 1);
    index = *close + 1;
    statement_begin = index;
    saw_expression_start = false;
    if (statements.size() != count + 1) return step::next;
    auto& declared = *statements.back();
    const auto* initializer = [&]() -> const parsed_expression* {
        if (auto* form = std::get_if<statement::destructuring_form>(&declared.form)) {
            return &form->initializer;
        }
        auto* form = std::get_if<statement::declaration_form>(&declared.form);
        return form && form->declaration && !form->declaration->initializer.empty()
            ? &form->declaration->initializer : nullptr;
    }();
    // The initializer is one `value as T`.
    const auto is_cast = [](const expression_text& tree) {
        return tree.root.children.size() == 1 &&
            tree.root.children.front().kind == expression_kind::is_as &&
            tree.tokens[tree.root.children.front().op].text == "as";
    };
    if (initializer == nullptr || !is_cast(initializer->tree())) {
        context.add_diagnostic("let-else-initializer", diagnostic_severity::error,
                               tokens[separator].span,
                               "a let-else declaration's initializer is 'value as T'");
        return step::next;
    }
    declared.span.end = tokens[*close].span.end;
    std::visit([&](auto& form) {
        using form_type = std::remove_cvref_t<decltype(form)>;
        if constexpr (std::is_same_v<form_type, statement::declaration_form> ||
                      std::is_same_v<form_type, statement::destructuring_form>) {
            form.else_body = std::move(else_body);
            form.else_keyword = tokens[keyword].span;
            form.is_let_else = true;
        }
    }, declared.form);
    return step::next;
}

// `assert<group, flags...>(condition, message);`
auto block_parser::parse_contract(const token& current) -> step {
    auto current_statement = std::make_unique<statement>(statement_kind::contract_statement);
    current_statement->span = current.span;
    if (!context.contract(index, current_statement->as<statement::contract_form>())) {
        return step::stop;
    }
    expect_semicolon("contract");
    current_statement->span.end = context.token_at(index - 1).span.end;
    statements.push_back(std::move(current_statement));
    statement_begin = index;
    saw_expression_start = false;
    return step::next;
}

auto block_parser::parse_expression_statement(const token& current) -> step {
    if (context.trace_enabled()) {
        context.trace_event("statement token index=" + std::to_string(index) +
            " begin=" + std::to_string(statement_begin) + " text=" + current.text + '@' +
            std::to_string(current.span.begin.line) + ':' +
            std::to_string(current.span.begin.column));
    }
    if (statement_begin != index) return step::next;
    statement_begin = index;
    saw_expression_start = true;
    if (current.kind == token_kind::punctuation &&
        (current.text == "@" || current.text == "?" || current.text == "=" ||
         current.text == ":" || current.text == "," || current.text == ")" ||
         current.text == "]")) {
        context.add_diagnostic(
            "invalid-statement-start", diagnostic_severity::error, current.span,
            "token cannot begin a statement");
        while (index < tokens.size() - 1 && context.token_at(index).text != ";" &&
               context.token_at(index).text != "}") {
            ++index;
        }
        if (context.token_at(index).text == ";") ++index;
        statement_begin = index;
        saw_expression_start = false;
        return step::next;
    }
    // `name: { ... }` is a declaration missing its `=`; only loops have labels.
    if (is_declaration_name(current) && context.token_at(index + 1).text == ":" &&
        context.token_at(index + 2).text == "{") {
        context.add_diagnostic("missing-equal-before-body", diagnostic_severity::error,
                               context.token_at(index + 2).span,
                               "expected '=' before '{' - did you mean '= {' ?");
        const auto close = bracket_close(tokens, index + 2, tokens.size() - 1);
        index = close ? *close + 1 : tokens.size() - 1;
        statement_begin = index;
        saw_expression_start = false;
        return step::next;
    }
    // `name: T = { ... }` or `name := { ... }` initializes an object with a block.
    const auto prefix = local_declaration_prefix_at(tokens, statement_begin, tokens.size());
    const auto declares_body = declares_function_type_or_namespace(tokens, prefix.name);
    if (is_declaration_name(tokens[prefix.name]) &&
        (context.token_at(prefix.name + 1).text == ":" ||
         context.token_at(prefix.name + 1).text == ":=") &&
        !declares_body) {
        const auto equals = context.token_at(prefix.name + 1).text == ":=" ? prefix.name + 1
            : type_end(tokens, prefix.name + 2, tokens.size() - 1,
                       context.experiment_enabled("type-operators"));
        const auto close = equals < tokens.size() - 1 &&
                (equals == prefix.name + 1 || tokens[equals].text == "=")
            ? context.diagnose_block_initializer(equals + 1, tokens[prefix.name].span)
            : std::nullopt;
        if (close) {
            index = *close + 1;
            if (context.token_at(index).text == ";") ++index;
            statement_begin = index;
            saw_expression_start = false;
            return step::next;
        }
    }
    ++index;
    if (context.trace_enabled()) {
        context.trace_event("expression start begin=" + std::to_string(statement_begin) +
            " index=" + std::to_string(index));
    }
    // The first `(`, `[` or `{` left open.
    auto unclosed = std::optional<std::size_t>{};
    const auto comprehension = context.experiment_enabled("comprehension");
    auto keyword_seen = false;
    index = context.find_top_level(statement_begin, tokens.size() - 1, angle_rule::expression,
        [&](std::size_t position) {
            return position != statement_begin &&
                (is_terminator(tokens[position]) || tokens[position].text == ";" ||
                 (declares_body && tokens[position].text == "{" &&
                  tokens[position - 1].text == "=") ||
                 (!std::exchange(keyword_seen, keyword_seen ||
                                     is_statement_keyword(tokens[position], comprehension)) &&
                  begins_statement_after_operand(tokens, position, comprehension)));
        },
        [&](std::size_t open) {
            if (!unclosed || open < *unclosed) unclosed = open;
        });
    if (unclosed) {
        const auto& open = tokens[*unclosed].text;
        context.add_diagnostic(
            open == "(" ? "unmatched-open-parenthesis"
                : open == "[" ? "unmatched-open-bracket" : "unmatched-open-brace",
            diagnostic_severity::error, tokens[*unclosed].span,
            open == "(" ? "expected ')'"
                : open == "[" ? "expected ']'"
                              : unclosed_brace_message(tokens[*unclosed].span.begin.line));
        // The statement ends at the `;` after the open bracket.
        if (const auto end = unclosed_end(tokens, *unclosed, index); end < index) index = end + 1;
        statement_begin = index;
        saw_expression_start = false;
        return step::next;
    }
    // The body of a local function, type or namespace, which `flush` reports,
    // ends its declaration.
    if (declares_body && context.token_at(index).text == "{") {
        if (const auto close = bracket_close(tokens, index, tokens.size() - 1)) {
            index = *close + 1;
            if (context.token_at(index).text == ";") ++index;
            flush();
            return step::next;
        }
    }
    // A missing `;` is reported unless the statement has another error.
    auto missing_semicolon = false;
    if (const auto& next = context.token_at(index); index < tokens.size() - 1) {
        if (is_terminator(next)) {
            // A local function, which `flush` reports, may end at its body's `}`.
            const auto local_function = tokens[statement_begin + 1].text == ":" &&
                is_function_signature(tokens, statement_begin + 2, index);
            missing_semicolon = next.text == "}" && !local_function;
        }
        else if (next.text == ")") {
            context.add_diagnostic(
                "unmatched-close-parenthesis", diagnostic_severity::error,
                next.span, "')' has no matching '('");
        }
        else if (next.text == "]") {
            context.add_diagnostic(
                "unmatched-close-bracket", diagnostic_severity::error,
                next.span, "']' has no matching '['");
        }
        else if (next.text == ";") {
            ++index;
        }
        else if (next.kind == token_kind::keyword ||
                 begins_statement_after_operand(tokens, index, comprehension)) {
            missing_semicolon = true;
        }
    }
    if (context.trace_enabled()) {
        context.trace_event("expression end begin=" + std::to_string(statement_begin) +
            " index=" + std::to_string(index));
    }
    const auto reported = context.diagnostic_count();
    auto last = context.token_at(index - 1).span;
    // A function expression's `;` goes after its end.
    if (is_function_expression_name(context.token_at(index - 1).text)) {
        last.begin = {last.end.line, last.end.column - 1};
    }
    if (index < tokens.size()) {
        flush();
    }
    if (missing_semicolon && context.diagnostic_count() == reported) {
        context.add_diagnostic("missing-semicolon", diagnostic_severity::error, last,
                               "expected ';' at end of statement");
    }
    return step::next;
}

}

auto statement_parser::parse_block(std::vector<std::unique_ptr<statement>>& statements,
                                   std::size_t& index, const token& terminating_token,
                                   std::size_t depth, bool single_statement) -> void {
    // Braces are bounded by `max_nesting_depth`; this bounds bodies nested
    // without braces, as in `for r do (x) for s do (y) f(x, y);`.
    if (depth > max_nesting_depth) {
        context.add_diagnostic(
            "statement-depth-limit-exceeded", diagnostic_severity::error,
            context.token_at(index).span,
            "statements are nested more than " + std::to_string(max_nesting_depth) +
                " levels deep");
        return;
    }
    if (context.trace_enabled()) {
        context.trace_event("statements enter index=" + std::to_string(index) +
            " terminator=" + terminating_token.text +
            '@' + std::to_string(terminating_token.span.begin.line) + ':' +
            std::to_string(terminating_token.span.begin.column));
    }
    auto block = block_parser{context, tokens, statements, index, terminating_token, depth};
    while (index < tokens.size() - 1) {
        if (single_statement && !statements.empty() &&
            !(context.token_at(index).kind == token_kind::keyword &&
              context.token_at(index).text == "else")) {
            break;
        }
        const auto before = index;
        if (block.parse_statement(context.token_at(index)) == step::stop) break;
        if (index == before) {
            context.add_diagnostic(
                "statement-progress-stalled", diagnostic_severity::error,
                context.token_at(index).span, "statement parsing made no progress");
            break;
        }
    }
    if (depth == 0) {
        auto loops = std::vector<statement::loop_form*>{};
        auto counts = std::map<std::string, std::size_t>{};
        auto unknown = std::size_t{0};
        check_jumps(context, statements, loops, counts, unknown);
    }
}

}
