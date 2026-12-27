#include "parser_context.hpp"

#include "cpp1_text.hpp"
#include "diagnostic_codes.hpp"
#include "expression_problems.hpp"
#include "interpolation.hpp"
#include "name_spelling.hpp"
#include "passing_words.hpp"
#include "source_nodes.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <functional>
#include <iostream>
#include <ranges>
#include <unordered_set>

namespace cppfrontier::parser_detail {

auto empty_initializer(const token_list& tokens, std::size_t begin, std::size_t end)
    -> std::optional<std::size_t> {
    const auto equals = find_top_level(tokens, begin, end, angle_rule::declaration,
        [&](std::size_t position) {
            return tokens[position].text == "=" || tokens[position].text == ":=";
        });
    if (equals == end || (tokens[equals].text != "=" && tokens[equals].text != ":=")) {
        return std::nullopt;
    }
    auto next = equals + 1;
    while (next < end && tokens[next].text == ";") ++next;
    if (next != end && tokens[next].text != "}") return std::nullopt;
    return equals;
}

auto template_argument_close(const token_list& tokens, std::size_t open)
    -> std::optional<std::size_t> {
    return detail::template_argument_close(token_text(tokens), token_operand(tokens), open,
                                           tokens.size());
}

auto template_argument_closes(const token_list& tokens) -> argument_closes {
    return detail::template_argument_closes(token_text(tokens), token_operand(tokens),
                                            tokens.size());
}

auto is_type_marker(const token_list& tokens, std::size_t position, bool type_operators) -> bool {
    if (position + 1 >= tokens.size() || tokens[position].kind != token_kind::keyword ||
        tokens[position].text != "type") {
        return false;
    }
    const auto& next = tokens[position + 1];
    if (type_operators && next.text == "(") return true;
    // `type pre(` or `type pre<` begins a contract after the kind `type`.
    if ((next.text == "pre" || next.text == "post") && !next.escaped_identifier &&
        position + 2 < tokens.size() &&
        (tokens[position + 2].text == "(" || tokens[position + 2].text == "<")) {
        return false;
    }
    return next.text == "::" || next.text == "decltype" || next.text == "*" ||
        next.text == "const" || next.kind == token_kind::identifier;
}

auto is_type_kind(const token_list& tokens, std::size_t position) -> bool {
    return position < tokens.size() && tokens[position].kind == token_kind::keyword &&
        tokens[position].text == "type" && !is_type_marker(tokens, position);
}

auto is_requires_body(const token_list& tokens, std::size_t open) -> bool {
    if (open == 0) return false;
    auto before = open - 1;
    if (tokens[before].text == ")") {
        const auto parameters = bracket_open(tokens, 0, before);
        if (!parameters || *parameters == 0) return false;
        before = *parameters - 1;
    }
    return tokens[before].text == "requires";
}

auto top_level_items(const token_list& tokens, std::size_t begin, std::size_t end, angle_rule rule,
                     const argument_closes* closes)
    -> std::vector<std::pair<std::size_t, std::size_t>> {
    auto result = std::vector<std::pair<std::size_t, std::size_t>>{};
    for (auto item = begin; item < end;) {
        const auto comma = find_top_level(tokens, item, end, rule,
            [&](std::size_t position) { return tokens[position].text == ","; }, {}, closes);
        if (comma > item) result.emplace_back(item, comma);
        if (comma < end && tokens[comma].text != ",") break;
        item = comma + 1;
    }
    return result;
}

auto is_type_start(const token_list& tokens, std::size_t position) -> bool {
    if (position >= tokens.size()) return false;
    const auto& value = tokens[position];
    // `int*` is a Cpp1 declarator, diagnosed where the type is checked.
    return value.text == "*" || value.text == "const" || is_type_name(value) ||
        value.kind == token_kind::pointer_dereference ||
        is_type_marker(tokens, position) ||
        (value.text == "::" && position + 1 < tokens.size() && is_type_name(tokens[position + 1]));
}

auto type_end(const token_list& tokens, std::size_t begin, std::size_t end, bool type_operators)
    -> std::size_t {
    if (begin >= end) return begin;
    auto position = begin;
    if (is_type_marker(tokens, position)) ++position;
    while (position < end && (tokens[position].text == "*" || tokens[position].text == "const")) {
        ++position;
    }
    if (position < end && is_type_marker(tokens, position)) ++position;
    if (position >= end) return end;
    // Qualifiers alone omit the `_` wildcard: `x: const = 1;`.
    if (position > begin && (tokens[position].text == "=" || tokens[position].text == "==")) {
        return position;
    }
    if (tokens[position].text == "(") {
        const auto close = bracket_close(tokens, position, end);
        if (!close) return end;
        // A function type may declare `throws`, `throws(E)` or `noexcept`.
        const auto arrow = detail::exception_specifier_end(tokens, *close + 1, end);
        if (arrow < end && tokens[arrow].text == "->") {
            return type_end(tokens, arrow + 1, end, type_operators);
        }
        // `(A | B) | C`: another operand follows the group.
        if (type_operators && arrow + 1 < end &&
            (tokens[arrow].text == "|" || tokens[arrow].text == "&")) {
            return type_end(tokens, arrow + 1, end, type_operators);
        }
        return arrow;
    }
    // `::name` is qualified from the global namespace.
    if (tokens[position].text == "::" && position + 1 < end) ++position;
    if (!is_type_name(tokens[position]) &&
        tokens[position].kind != token_kind::pointer_dereference) {
        return end;
    }

    ++position;
    // `decltype(expression)` and `type_of(expression)` are single type operands.
    if ((tokens[position - 1].text == "decltype" || tokens[position - 1].text == "type_of") &&
        position < end && tokens[position].text == "(") {
        const auto close = bracket_close(tokens, position, end);
        if (!close) return end;
        position = *close + 1;
    }
    return find_top_level(tokens, position, end, angle_rule::type, [&](std::size_t at) {
        const auto& value = tokens[at];
        // A contract `pre(...)` or `post<...>(...)` follows a complete type.
        const auto is_contract = (value.text == "pre" || value.text == "post") &&
            value.kind == token_kind::identifier && tokens[at - 1].text != "::" &&
            at + 1 < end && (tokens[at + 1].text == "(" || tokens[at + 1].text == "<");
        // A misplaced `throws` or `noexcept` after a return type is reported as out of order.
        const auto is_throws = detail::is_exception_specifier(value.text) && tokens[at - 1].text != "::";
        const auto operand = type_operators &&
            (tokens[at - 1].text == "|" || tokens[at - 1].text == "&");
        return value.text == "," || value.text == "=" || value.text == "==" ||
            value.text == ";" || value.text == "{" || value.text == "requires" || is_contract || is_throws ||
            (value.text == "(" && tokens[at - 1].text != "decltype" && !operand);
    });
}

auto type_grammar_end(const token_list& tokens, std::size_t begin, std::size_t end,
                      bool type_operators) -> std::size_t {
    const auto text = [&](std::size_t at) -> std::string_view {
        return at < end ? std::string_view{tokens[at].text} : std::string_view{};
    };
    // The `>` closing the list at `open`; a `>>` at `end` may close it too. A
    // `>>` before `end` closes only lists the type opens.
    const auto list_end = [&](std::size_t open) -> std::optional<std::size_t> {
        if (const auto close = angle_close(tokens, open, end)) {
            auto depth = std::size_t{0};
            for (auto at = open; at < *close; ++at) {
                if (detail::is_open_bracket(tokens[at].text)) at = *bracket_close(tokens, at, end);
                else if (tokens[at].text == "<") ++depth;
                else depth -= detail::angle_closes(tokens[at].text);
            }
            return detail::angle_closes(tokens[*close].text) > depth ? std::optional{*close}
                                                                     : *close + 1;
        }
        const auto outer = angle_close(tokens, open, std::min(end + 1, tokens.size()));
        return outer && *outer == end ? std::optional{end} : std::nullopt;
    };
    auto at = begin;
    if (at < end && is_type_marker(tokens, at)) ++at;
    while (text(at) == "*" || text(at) == "const") ++at;
    if (at < end && is_type_marker(tokens, at)) ++at;
    if (at >= end) return at;
    if (text(at) == "(") {
        const auto close = bracket_close(tokens, at, end);
        if (!close) return at;
        at = detail::exception_specifier_end(tokens, *close + 1, end);
        if (text(at) == "->") {
            ++at;
            if (text(at) == "forward" || text(at) == "forward_ref") ++at;
            return type_grammar_end(tokens, at, end, type_operators);
        }
        // `(A | B) | C` (experiment `type-operators`).
        if (!type_operators) return at;
    }
    else if ((text(at) == "decltype" || text(at) == "type_of") && text(at + 1) == "(") {
        const auto close = bracket_close(tokens, at + 1, end);
        if (!close) return at;
        at = *close + 1;
    }
    else if (text(at) == "_" && text(at + 1) == "is") {
        return type_grammar_end(tokens, at + 2, end, type_operators);
    }
    else if (text(at) == "auto") {
        ++at;
    }
    else if (is_cpp1_fundamental_word(text(at)) && !text(at + 1).starts_with("::")) {
        while (is_cpp1_fundamental_word(text(at))) ++at;
    }
    else {
        if (text(at) == "::") ++at;
        if (at >= end || !is_type_name(tokens[at])) return at;
        ++at;
    }
    // Template lists and `::` member names.
    for (;;) {
        if (text(at) == "<") {
            const auto close = list_end(at);
            if (!close) return at;
            at = *close;
        }
        else if (text(at) == "::" && at + 1 < end &&
                 (is_type_name(tokens[at + 1]) || tokens[at + 1].text == "template")) {
            at += tokens[at + 1].text == "template" ? 3 : 2;
        }
        else {
            break;
        }
    }
    // A pack `T...` or pack index `T...[I]`, and a Cpp1 reference `T&` or `T&&`, which is
    // reported later.
    if (text(at) == "...") {
        if (text(at + 1) != "[") return at + 1;
        const auto close = bracket_close(tokens, at + 1, end);
        return close ? *close + 1 : at + 1;
    }
    if (type_operators && (text(at) == "|" || text(at) == "&") && at + 1 < end) {
        return type_grammar_end(tokens, at + 1, end, type_operators);
    }
    if ((text(at) == "&" || text(at) == "&&") && at + 1 == end) return end;
    return at;
}

auto destructuring_names_end(const token_list& tokens, std::size_t begin)
    -> std::optional<std::size_t> {
    return detail::destructuring_names_end(tokens, begin, [](const token& value) {
        return is_declaration_name(value) || value.text == "_";
    });
}

token_cursor::token_cursor(const source_text& source,
                           const token_list& tokens,
                           std::vector<diagnostic>& diagnostics,
                           trace_sink trace,
                           const std::vector<source_replacement>* replacements,
                           const experiment_set* experiments)
    : source_{&source}, tokens_{&tokens}, argument_closes_{template_argument_closes(tokens)},
      diagnostics_{&diagnostics}, trace_{trace}, replacements_{replacements},
      experiments_{experiments} {}

auto token_cursor::token_inserted(std::size_t position) -> void {
    for (auto& close : argument_closes_) {
        if (close && *close >= position) ++*close;
    }
    argument_closes_.insert(argument_closes_.begin() + static_cast<std::ptrdiff_t>(position),
                            std::nullopt);
}

auto token_cursor::experiment_enabled(experiment_id id) const noexcept -> bool {
    return experiments_ != nullptr && experiments_->enabled(id);
}

auto token_cursor::grammar() const -> expression_grammar {
    return experiments_ != nullptr ? grammar_of(*experiments_) : expression_grammar{};
}

auto token_cursor::token_at(std::size_t position) const -> const token& {
    return position < tokens_->size() ? (*tokens_)[position] : tokens_->back();
}

auto token_cursor::token_count() const noexcept -> std::size_t {
    return tokens_->size();
}

auto token_cursor::trace_enabled() const noexcept -> bool {
    return trace_.kind == trace_sink_kind::stderr_stream;
}

auto token_cursor::trace_event(std::string_view message) const -> void {
    if (trace_.kind != trace_sink_kind::stderr_stream) return;
    std::cerr << message << '\n';
}

auto token_cursor::source_at(source_position begin, source_position end) const -> std::string {
    if (!replacements_) return source_->text_between(begin, end);
    const auto key = [](source_position value) { return std::pair{value.line, value.column}; };
    auto result = std::string{};
    auto position = begin;
    // Appends `text`, apart from a word it would otherwise join, as in `}x`
    // after a function expression's replacement by its name.
    const auto append = [&](std::string_view text) {
        if (!result.empty() && !text.empty() && detail::is_identifier_continue(result.back()) &&
            detail::is_identifier_continue(text.front())) {
            result += ' ';
        }
        result += text;
    };
    // Replacements are ordered by start; each one taken covers those nested in it,
    // and is followed by the line breaks it covers, so the text keeps its lines.
    const auto first = std::lower_bound(replacements_->begin(), replacements_->end(), begin,
        [&](const auto& replacement, source_position value) {
            return key(replacement.span.begin) < key(value);
        });
    for (const auto& replacement : std::ranges::subrange(first, replacements_->end())) {
        if (key(replacement.span.begin) < key(position)) continue;
        if (key(replacement.span.end) > key(end)) {
            if (key(replacement.span.begin) >= key(end)) break;
            continue;
        }
        append(source_->text_between(position, replacement.span.begin));
        append(replacement.text);
        result.append(replacement.span.end.line - replacement.span.begin.line, '\n');
        position = replacement.span.end;
    }
    append(source_->text_between(position, end));
    return result;
}

auto token_cursor::locate_rewritten(parsed_expression& text, source_position begin,
                                    const std::vector<source_replacement>& own) const -> void {
    const auto key = [](source_position value) { return std::pair{value.line, value.column}; };
    const auto from = [&](const std::vector<source_replacement>& replacements) {
        return std::lower_bound(replacements.begin(), replacements.end(), begin,
            [&](const auto& replacement, source_position value) {
                return key(replacement.span.begin) < key(value);
            });
    };
    // `own` merged with the function expressions' replacements on the lines
    // of the text, which keeps the source's lines.
    auto merged = std::vector<source_replacement>{};
    if (!own.empty() && replacements_ != nullptr) {
        merged = own;
        const auto last_line = begin.line + static_cast<std::uint32_t>(
            std::ranges::count(text.source(), '\n'));
        for (auto at = from(*replacements_);
             at != replacements_->end() && at->span.begin.line <= last_line; ++at) {
            merged.push_back(*at);
        }
        std::ranges::stable_sort(merged, {}, [&](const source_replacement& value) {
            return key(value.span.begin);
        });
    }
    const auto& replacements = !merged.empty() ? merged
        : !own.empty() || replacements_ == nullptr ? own : *replacements_;
    if (replacements.empty()) return;
    auto next = from(replacements);
    auto at = begin;
    const auto advance = [&](std::string_view spelled) {
        for (const auto value : spelled) {
            at.column = value == '\n' ? 1 : at.column + 1;
            if (value == '\n') ++at.line;
        }
    };
    auto rewritten = std::vector<rewritten_token>{};
    const auto& tokens = text.tree().tokens;
    for (auto index = std::size_t{0}; index < tokens.size() && next != replacements.end();
         ++index) {
        const auto& value = tokens[index];
        while (next != replacements.end() && key(next->span.begin) < key(at)) ++next;
        // The replacement may begin before the end of `leading`, which holds a
        // space that `source_at` adds before it.
        const auto before = at;
        advance(value.leading);
        if (next != replacements.end() && next->text == value.text &&
            key(before) <= key(next->span.begin) && key(next->span.begin) <= key(at)) {
            rewritten.push_back({index, next->span,
                                 source_->text_between(next->span.begin, next->span.end)});
            at = next->span.end;
            ++next;
            continue;
        }
        advance(value.spelling.empty() ? value.text : value.spelling);
    }
    if (!rewritten.empty()) text.rewrite(std::move(rewritten));
}

auto token_cursor::quoted(const token& written) const -> std::string {
    auto text = source_->text_between(written.span.begin, written.span.end);
    return text.empty() ? written.text : text;
}

auto token_cursor::syntax_text(std::size_t begin, std::size_t end) const -> std::string {
    if (begin >= end || begin >= token_count()) return {};
    end = std::min(end, token_count());
    return source_at(token_at(begin).span.begin, token_at(end - 1).span.end);
}

auto token_cursor::has_unlexed_text(std::size_t begin, std::size_t end) const -> bool {
    // The gap after the last token holds text the lexer dropped from the end, too.
    // The `#` of a directive is reported apart from the code around it.
    end = std::min(end + 1, token_count());
    for (auto position = begin; position + 1 < end; ++position) {
        const auto gap = source_at(token_at(position).span.end, token_at(position + 1).span.begin);
        const auto first = gap.find_first_not_of(" \t\r\n");
        const auto directive = first != std::string::npos && gap[first] == '#' &&
            gap.find('\n') < first;
        if (first != std::string::npos && !directive && gap.compare(first, 2, "//") != 0 &&
            gap.compare(first, 2, "/*") != 0) {
            return true;
        }
    }
    return false;
}

constexpr auto stray_template_close_message =
    std::string_view{"'>' follows the end of the template parameter list - remove it"};

auto token_cursor::syntax_type(std::size_t begin, std::size_t end, bool pack) -> type_id {
    if (begin >= end || begin >= token_count()) return {};
    end = std::min(end, token_count());
    auto result = parse_type(syntax_text(begin, end),
                             {token_at(begin).span.begin, token_at(end - 1).span.end},
                             grammar());
    check_type_operators(result, false);
    check_type_tokens(begin, end);
    check_type_parts(result, true, true);
    check_type_arguments(result, begin, end);
    if (!pack) check_pack_type(result);
    return result;
}

// `Ts...` expands a pack of types, which a declared type is not.
auto token_cursor::check_pack_type(const type_id& type) -> void {
    if (type.core().kind != type_kind::pack) return;
    add_diagnostic("pack-expansion-type", diagnostic_severity::error, type.span,
                   "'" + type.text + "' expands a pack of types, which only a template "
                   "argument list, as 'std::tuple<Ts...>', or a pack of bases 'this: Ts...' "
                   "holds; a pack of values is a parameter 'xs...: Ts'");
}

// `x: Ts...` for the pack `x...: Ts`.
auto token_cursor::check_parameter_pack_type(const type_id& type, std::string_view name) -> void {
    if (type.core().kind != type_kind::pack) return;
    const auto element = std::string{without_suffix(type.text, pack_suffix)};
    add_diagnostic("parameter-pack-type", diagnostic_severity::error, type.span,
                   "a parameter pack is declared as '" + std::string{name} + "...: " +
                       element + "'");
}

auto token_cursor::check_type_arguments(const type_id& type, std::size_t begin, std::size_t end)
    -> void {
    // `std::vector<for>`: a statement keyword names no type.
    for (const auto& component : type.components) {
        if (std::ranges::find(statement_keywords, component.identifier) !=
            statement_keywords.end()) {
            add_diagnostic(keyword_type_code, diagnostic_severity::error, type.span,
                           "'" + component.identifier + "' is a keyword, not a type");
            return;
        }
    }
    if (type.kind == type_kind::constant && !type.children.empty() &&
        type.children.front().kind == type_kind::constant) {
        add_diagnostic("duplicate-const", diagnostic_severity::error, type.span,
                       "'const' is written twice");
        return;
    }
    // `decltype(e)` holds an expression, which is checked as one.
    if (type.kind == type_kind::decltype_of) {
        auto first = begin;
        while (first < end && !(token_at(first).span.begin.line == type.span.begin.line &&
                                token_at(first).span.begin.column == type.span.begin.column)) {
            ++first;
        }
        const auto close = first + 1 < end && token_at(first + 1).text == "("
            ? bracket_close(*tokens_, first + 1, end) : std::nullopt;
        if (close && *close > first + 2) {
            const auto start = token_at(first + 2).span.begin;
            diagnose_juxtaposition(expression(source_at(start, token_at(*close - 1).span.end), start),
                                   first + 2, *close, false);
        }
    }
    for (const auto& child : type.children) check_type_arguments(child, begin, end);
    for (const auto& component : type.components) {
        for (const auto& argument : component.arguments) {
            if (argument.kind != type_kind::expression) {
                check_type_arguments(argument, begin, end);
                continue;
            }
            // The tokens [first, last) that spell the argument.
            const auto starts_at = [&](std::size_t at, source_position position) {
                return token_at(at).span.begin.line == position.line &&
                    token_at(at).span.begin.column == position.column;
            };
            auto first = begin;
            while (first < end && !starts_at(first, argument.span.begin)) ++first;
            auto last = first;
            while (last < end && !(token_at(last).span.end.line == argument.span.end.line &&
                                   token_at(last).span.end.column == argument.span.end.column)) {
                ++last;
            }
            if (last == end) continue;
            // `R(int)` is a Cpp1 function type, whose parameters are types.
            const auto value = expression(argument.text, argument.span.begin);
            const auto& tree = value.tree();
            const auto& root = tree.root.kind == expression_kind::sequence &&
                    tree.root.children.size() == 1
                ? tree.root.children.front() : tree.root;
            if (root.kind == expression_kind::call &&
                std::any_of(std::next(root.children.begin()), root.children.end(),
                            [&](const cppfrontier::expression& item) {
                                return item.kind == expression_kind::name &&
                                    item.last == item.first + 1 &&
                                    is_fundamental_type_name(tree.tokens[item.first].text);
                            })) {
                continue;
            }
            diagnose_juxtaposition(value, first, last + 1, false);
        }
    }
}

auto token_cursor::check_type_tokens(std::size_t begin, std::size_t end) -> void {
    // A type operator without its experiment is reported by `check_type_operators`.
    const auto used = type_grammar_end(*tokens_, begin, end, true);
    if (used >= end) return;
    auto unclosed = std::optional<std::size_t>{};
    find_top_level(begin, end, angle_rule::type, [](std::size_t) { return false; },
                   [&](std::size_t open) {
                       if (!unclosed) unclosed = open;
                   });
    if (unclosed && (token_at(*unclosed).text == "(" || token_at(*unclosed).text == "[")) {
        const auto parenthesis = token_at(*unclosed).text == "(";
        add_diagnostic(parenthesis ? unmatched_open_parenthesis_code : unmatched_open_bracket_code,
                       diagnostic_severity::error, token_at(*unclosed).span,
                       parenthesis ? "expected ')'" : "expected ']'");
        return;
    }
    if (diagnose_unparenthesized_contract(used)) return;
    if (diagnose_cpp1_declarator(begin, end)) return;
    // `T::template X<int>` names a member template, which Cpp2 writes `T::X<int>`.
    for (auto position = begin; position < end; ++position) {
        if (std::string_view{token_at(position).text}.ends_with("::template")) {
            add_diagnostic("cpp1-template-keyword", diagnostic_severity::error,
                           token_at(position).span,
                           "'::template' is Cpp1 - Cpp2 names a member template without "
                           "'template', as 'T::X<int>'");
            return;
        }
    }
    if (used > begin && token_at(used - 1).text == "typename") {
        add_diagnostic(cpp1_typename_code, diagnostic_severity::error, token_at(used - 1).span,
                       std::string{cpp1_typename_message});
        return;
    }
    // `lazy T` without the `lazy` experiment.
    if (used == begin + 1 && token_at(begin).kind == token_kind::identifier &&
        !token_at(begin).escaped_identifier && token_at(begin).text == "lazy" &&
        is_type_start(*tokens_, used)) {
        add_diagnostic(experiment_form_code, diagnostic_severity::error, token_at(begin).span,
                       experiment_message("lazy T", "a type", "lazy"));
        return;
    }
    const auto& stray = token_at(used);
    add_diagnostic(unexpected_type_token_code, diagnostic_severity::error, stray.span,
                   stray.text == "["
                       ? std::string{"C-style array types are not allowed, use std::array instead"}
                       : used == begin ? "expected a type, not '" + stray.text + "'"
                       : stray.text == "<" && used > begin &&
                               token_at(used - 1).kind == token_kind::identifier &&
                               !is_fundamental_type_name(token_at(used - 1).text)
                       ? std::string{"expected '>' to close the template argument list"}
                       : stray.text == ":="
                       ? std::string{"':=' is not part of the type - write 'name: type = value', "
                                     "or 'name := value' to deduce the type"}
                       : "'" + stray.text + "' is not part of the type - is a ',', '=' or ';' "
                         "missing?");
}

auto token_cursor::cpp1_declarator(std::size_t begin, std::size_t end) const
    -> std::optional<cpp1_declarator_spelling> {
    const auto is_suffix = [&](std::size_t index) {
        const auto& text = token_at(index).text;
        return text == "&" || text == "&&" || text == "const" || text == "volatile" ||
            text == "const*" ||
            text.find_first_not_of('*') == std::string::npos;
    };
    auto base_end = end;
    while (base_end > begin && is_suffix(base_end - 1)) --base_end;
    auto base = syntax_text(begin, base_end);
    auto suffixes = std::vector<std::string>{};
    // `int*` is one token, whose `*` begins the declarator.
    if (base_end > begin && token_at(base_end - 1).kind == token_kind::pointer_dereference) {
        const auto& last = token_at(base_end - 1).text;
        base = syntax_text(begin, base_end - 1);
        const auto word = !base.empty() &&
            (std::isalnum(static_cast<unsigned char>(base.back())) || base.back() == '_');
        base += (word ? " " : "") + last.substr(0, last.size() - 1);
        suffixes.emplace_back("*");
    }
    // `int S::*` is a Cpp1 pointer to member, which has no Cpp2 spelling.
    if (base.empty() || base.ends_with("::")) return std::nullopt;
    for (auto index = base_end; index < end; ++index) {
        const auto& text = token_at(index).text;
        if (text == "const*") suffixes.insert(suffixes.end(), {"const", "*"});
        else if (text.starts_with('*')) suffixes.insert(suffixes.end(), text.size(), "*");
        else suffixes.push_back(text);
    }
    if (suffixes.empty()) return std::nullopt;
    // Cpp1 declarators read right to left; Cpp2 qualifiers read left to right.
    auto result = cpp1_declarator_spelling{base, {}, false};
    for (const auto& suffix : suffixes) {
        result.written += (suffix == "const" || suffix == "volatile" ? " " : "") + suffix;
    }
    for (const auto& suffix : std::views::reverse(suffixes)) {
        if (suffix == "&" || suffix == "&&") result.reference = true;
        else result.cpp2 += suffix == "*" ? "*" : suffix + " ";
    }
    result.cpp2 += base;
    return result;
}

// A type in [begin, end) that Cpp2 does not read, ending in a Cpp1
// declarator's `*`, `&`, `&&`, `const` and `volatile`, as in `int*` or `int const&`.
auto token_cursor::diagnose_cpp1_declarator(std::size_t begin, std::size_t end) -> bool {
    end = find_top_level(begin, end, angle_rule::type, [&](std::size_t at) {
        return token_at(at).text == "=" || token_at(at).text == "==";
    });
    const auto declarator = cpp1_declarator(begin, end);
    if (!declarator) return false;
    const auto span = source_span{token_at(begin).span.begin, token_at(end - 1).span.end};
    if (declarator->reference) {
        add_diagnostic(cpp1_reference_type_code, diagnostic_severity::error, span,
                       "'" + declarator->written + "' is a Cpp1 reference type; Cpp2 types "
                       "have no references - use a passing style such as 'inout' instead");
    }
    else {
        add_diagnostic("cpp1-declarator", diagnostic_severity::error, span,
                       "'" + declarator->written + "' is a Cpp1 declarator; write the Cpp2 "
                       "type '" + declarator->cpp2 + "'");
    }
    return true;
}

auto token_cursor::check_alias_type(std::size_t begin, std::size_t end) -> void {
    if (begin >= end) return;
    const auto parsed = parse_type(syntax_text(begin, end),
                                   {token_at(begin).span.begin, token_at(end - 1).span.end},
                                   grammar());
    check_type_operators(parsed, false);
    check_type_tokens(begin, end);
    // An alias names a type, which no initializer deduces.
    check_type_parts(parsed, false, true);
    check_type_arguments(parsed, begin, end);
    check_pack_type(parsed);
}

auto token_cursor::check_namespace_alias(std::size_t begin, std::size_t end) -> void {
    auto at = begin + (token_at(begin).text == "::" ? 1 : 0);
    while (at + 1 < end && is_declaration_name(token_at(at)) && token_at(at + 1).text == "::") {
        at += 2;
    }
    // `_` names no namespace, so it is no component of one's name.
    auto text = std::string{"::"};
    for (auto index = begin; index < end; ++index) text += token_at(index).text;
    text += "::";
    if (at + 1 == end && is_declaration_name(token_at(at)) &&
        text.find("::_::") == std::string::npos) {
        return;
    }
    if (at + 1 < end && is_declaration_name(token_at(at))) ++at;
    add_diagnostic(invalid_namespace_alias_code, diagnostic_severity::error,
                   token_at(std::min(at, end - 1)).span,
                   "a namespace alias's value is a namespace name, such as 'std' or 'a::b'");
}

namespace {

// The codes that this file reports in several places.
constexpr auto empty_default_argument_code = "empty-default-argument";
constexpr auto function_type_parameter_code = "function-type-parameter";
constexpr auto invalid_template_parameter_code = "invalid-template-parameter";
constexpr auto invalid_this_specifier_code = "invalid-this-specifier";
constexpr auto nested_wildcard_code = "nested-wildcard";
constexpr auto parameter_default_semicolon_code = "parameter-default-semicolon";
constexpr auto unterminated_template_parameters_code = "unterminated-template-parameters";


}

auto token_cursor::check_type_operators(const type_id& type, bool constraint) -> void {
    // Without the experiment, `|` and `&` are not parsed as type operators.
    if (!experiment_enabled("type-operators")) {
        const auto parsed = parse_type(type.text, type.span, {.type_operators = true});
        if (const auto* found = find_type_operator(parsed)) {
            add_diagnostic("type-operator-experiment", diagnostic_severity::error, found->span,
                           "the type operator '" +
                               std::string{found->kind == type_kind::union_type ? "|" : "&"} +
                               "' requires '-experiment=type-operators'");
        }
        return;
    }
    if (type.is_operator()) {
        const auto symbol = type.kind == type_kind::union_type ? "|" : "&";
        // Outside a constraint, `int&` is a Cpp1 reference.
        if (type.kind == type_kind::intersection_type && !constraint &&
            type.children.size() == 2 && !type.children.front().empty() &&
            type.children.back().empty()) {
            // As without the experiment, `* int&` is a pointer to the reference `int&`.
            const auto* referred = &type.children.front();
            while (referred->kind == type_kind::pointer && referred->children.size() == 1) {
                referred = &referred->children.front();
            }
            const auto whole = referred == &type.children.front();
            const auto offset = whole ? 0 : type.text.rfind(referred->text);
            add_diagnostic(cpp1_reference_type_code, diagnostic_severity::error,
                           {whole ? type.span.begin : referred->span.begin, type.span.end},
                           "'" + type.text.substr(offset == std::string::npos ? 0 : offset) +
                               "' is a Cpp1 reference type; Cpp2 types have no "
                               "references - use a passing style such as 'inout' instead");
            return;
        }
        if (std::any_of(type.children.begin(), type.children.end(),
                        [](const type_id& child) { return child.empty(); })) {
            add_diagnostic("type-operator-single", diagnostic_severity::error, type.span,
                           "the type operator '" + std::string{symbol} +
                               "' needs a type on both sides");
            return;
        }
        if (type.kind == type_kind::intersection_type && !constraint) {
            add_diagnostic("type-operator-constraint", diagnostic_severity::error, type.span,
                           "'&' combines constraints, not types: an intersection of types has "
                           "no Cpp1 lowering, so it is allowed only in a template parameter or "
                           "'_ is' constraint");
            return;
        }
    }
    // `_ is C` holds its constraint as its child.
    const auto in_constraint = type.is_operator() ? constraint : type.kind == type_kind::deduced;
    for (const auto& child : type.children) check_type_operators(child, in_constraint);
    for (const auto& component : type.components) {
        for (const auto& argument : component.arguments) {
            check_type_operators(argument, false);
            if (argument.kind != type_kind::expression) continue;
            // `std::vector<int | std::string>` is an expression, which `int` cannot be part of.
            const auto combined = parse_type(argument.text, argument.span, grammar());
            if (combined.is_operator() &&
                std::any_of(combined.children.begin(), combined.children.end(),
                            [](const type_id& operand) {
                                return operand.kind == type_kind::fundamental ||
                                    operand.kind == type_kind::pointer ||
                                    operand.kind == type_kind::constant;
                            })) {
                add_diagnostic("type-operator-argument", diagnostic_severity::error,
                               argument.span,
                               "in a template argument '|' and '&' are Cpp1 operators; write "
                               "'type " + argument.text + "' for a type combination");
            }
        }
    }
}

// Whether a name in `span` is declared as a pack, `name...`, before it.
auto token_cursor::names_pack(source_span span) const -> bool {
    const auto before = [](source_position left, source_position right) {
        return std::pair{left.line, left.column} < std::pair{right.line, right.column};
    };
    auto packs = std::unordered_set<std::string_view>{};
    for (std::size_t at = 0; at < token_count() && before(token_at(at).span.begin, span.end); ++at) {
        const auto& token = token_at(at);
        if (!before(token.span.begin, span.begin)) {
            if (packs.contains(token.text)) return true;
        }
        else if (at + 1 < token_count() && token_at(at + 1).text == "...") packs.insert(token.text);
    }
    return false;
}

// `_` lowers to Cpp1's `auto`, so it may be what a declarator qualifies:
// the whole type, below `*` and `const`, or a function type's return type.
auto token_cursor::check_type_parts(const type_id& type, bool placeholder, bool top) -> void {
    if (type.kind == type_kind::deduced) {
        const auto* constraint = type.constraint();
        if (!placeholder) {
            // A qualifier with no type after it, as `const`, omits the `_`.
            const auto written = type.span.begin.line == 0 ? type.text
                                                            : source_at(type.span.begin, type.span.end);
            add_diagnostic(nested_wildcard_code, diagnostic_severity::error, type.span,
                           (written == type.text ? "'" + type.text + "'"
                                                 : "'" + written + "' with no type after it "
                                                   "deduces '_', which") +
                           " cannot be part of a template argument or default, a type "
                           "alias, a type operator or a function type's parameter; only a "
                           "declared type, its pointee or a function type's return type can be "
                           "deduced");
        }
        else if (!top && constraint != nullptr && constraint->is_operator()) {
            add_diagnostic(nested_wildcard_code, diagnostic_severity::error, type.span,
                           "an operator constraint '" + constraint->text +
                               "' applies only to a whole deduced type '_'");
        }
        else if (constraint != nullptr) {
            check_type_parts(*constraint, false, false);
        }
        return;
    }
    // `(x: int)` or `(x: int) throws` without `-> R` is not a function type.
    auto parameters = std::string_view{type.text};
    for (const auto specifier : {std::string_view{"throws"}, std::string_view{"noexcept"}}) {
        if (!parameters.ends_with(specifier)) continue;
        parameters.remove_suffix(specifier.size());
        while (parameters.ends_with(' ')) parameters.remove_suffix(1);
    }
    if (type.kind == type_kind::cpp1 && parameters.starts_with('(') && parameters.ends_with(')')) {
        add_diagnostic("function-type-return", diagnostic_severity::error, type.span,
                       "a function type needs '-> R' after its parameters, as in '" +
                           type.text + " -> void'");
        return;
    }
    // A generated `-> forward_ref _` return is a reference not written `&`;
    // `const int&` is reported whole, as is one Cpp2 does not read, `(int)&`.
    const auto& referred = type.kind == type_kind::constant && type.children.size() == 1
        ? type.children.front() : type;
    if ((referred.kind == type_kind::reference || referred.kind == type_kind::cpp1) &&
        referred.text.ends_with('&')) {
        add_diagnostic(cpp1_reference_type_code, diagnostic_severity::error, type.span,
                       "'" + type.text + "' is a Cpp1 reference type; Cpp2 types have no "
                       "references - use a passing style such as 'inout' instead");
        return;
    }
    if (type.is_function() && !type.children.empty() &&
        std::any_of(type.children.begin(), std::prev(type.children.end()),
                    [](const type_id& child) { return child.empty(); })) {
        add_diagnostic(function_type_parameter_code, diagnostic_severity::error, type.span,
                       "a function type's parameter is 'name: type' or 'name...: type', with "
                       "any passing style but 'forward'; it cannot be 'this' or have a default");
        return;
    }
    if (type.is_function() && !type.children.empty()) {
        for (std::size_t index = 0; index < type.parameters.size(); ++index) {
            const auto& child = type.children[index];
            if (!type.parameters[index].is_variadic || names_pack(child.span)) continue;
            add_diagnostic(function_type_parameter_code, diagnostic_severity::error, child.span,
                           "the type of a function type's parameter pack must name a pack, as 'Ts' in "
                           "'(xs...: Ts) -> int'");
            return;
        }
    }
    if (type.is_noexcept && !experiment_enabled("checked-noexcept")) {
        add_diagnostic(experiment_form_code, diagnostic_severity::error, type.span,
                       parser_detail::experiment_message("noexcept", "a signature", "checked-noexcept"));
        return;
    }
    if (type.throws_error && !experiment_enabled("typed-throws")) {
        add_diagnostic(experiment_form_code, diagnostic_severity::error, type.span,
                       parser_detail::experiment_message("throws(E)", "a signature", "typed-throws"));
        return;
    }
    const auto* returned_type = !type.is_function() || type.children.empty() ? nullptr
        : type.throws_error ? &type.children.back().components.back().arguments.front()
                            : &type.children.back();
    if (returned_type != nullptr && returned_type->text.starts_with('(')) {
        add_diagnostic("function-type-named-returns", diagnostic_severity::error,
                       returned_type->span,
                       "a function type cannot have named return values");
        return;
    }
    if (type.throws_error) {
        const auto& error = type.children.back().components.back().arguments.back();
        const auto problem = std::string_view{
            error.is_wildcard() || error.is_void() ? "'throws(E)' names the one error type of the function"
            : type.returns_forward
                ? "'throws(E)' cannot declare a function that returns by 'forward', since a std::expected holds no reference"
            : returned_type->is_wildcard() ? "'throws(E)' cannot declare a function with a deduced return type" : ""};
        if (!problem.empty()) {
            add_diagnostic(typed_throws_signature_code, diagnostic_severity::error, type.span, std::string{problem});
            return;
        }
    }
    // A `forward_ref _` return, the only reference left, is a placeholder, as
    // is `_...`, which is reported as a pack.
    const auto qualifies = type.kind == type_kind::pointer || type.kind == type_kind::constant ||
        type.kind == type_kind::reference || type.kind == type_kind::pack;
    for (const auto& child : type.children) {
        const auto returned = type.is_function() && &child == &type.children.back();
        check_type_parts(child, placeholder && (qualifies || returned), false);
    }
    for (const auto& component : type.components) {
        for (const auto& argument : component.arguments) check_type_parts(argument, false, false);
    }
}

// `f: (x: int) -> int` declares a function, which a parameter cannot be.
auto token_cursor::check_function_parameter(const type_id& type) -> void {
    if (!type.is_function()) return;
    add_diagnostic("function-parameter", diagnostic_severity::error, type.span,
                   "a parameter cannot be a function; a pointer to one is '*" + type.text + "'");
}

auto token_cursor::parameter_passing_style(const token& value) const
    -> std::optional<passing_style> {
    return value.escaped_identifier ? std::nullopt : passing_style_of(value.text);
}

auto token_cursor::diagnose_type_as_parameter(std::size_t begin, std::size_t end) -> bool {
    auto name = begin;
    if (name + 1 < end && parameter_passing_style(token_at(name))) ++name;
    if (name + 1 != end) return false;
    const auto& word = token_at(name);
    if (word.escaped_identifier && (word.text == "this" || word.text == "that")) {
        add_diagnostic(cpp1_keyword_name_code, diagnostic_severity::error, word.span,
                       word.text == "this"
                           ? "'this' is a Cpp1 keyword, so it cannot be declared as a name"
                           : "'that' names the source object of a copy or move, so it cannot "
                             "be declared as a name");
        return true;
    }
    if (word.escaped_identifier || !is_fundamental_type_name(word.text)) return false;
    add_diagnostic(cpp1_keyword_name_code, diagnostic_severity::error, word.span,
                   "'" + word.text + "' is a fundamental type, so it cannot be declared as a "
                   "name - a parameter is written 'name: " + word.text + "'");
    return true;
}

auto token_cursor::parse_parameter_range(std::size_t begin, std::size_t end,
                                         parameter& output, std::string_view style) -> bool {
    if (begin >= end) return false;

    auto position = begin;
    // The word at `at`; an escaped name is no word.
    const auto word = [&](std::size_t at) -> std::string_view {
        return token_at(at).escaped_identifier ? std::string_view{} : token_at(at).text;
    };
    const auto is_virtual_word = [&](std::size_t at) {
        const auto text = at < end ? word(at) : std::string_view{};
        return text == "virtual" || text == "override" || text == "final";
    };
    // `implicit out this` keeps a default or converting constructor from being
    // `explicit`; `virtual`, `override` or `final` marks a `this`. Each is
    // written at most once, in either order, and a constructor taking both is
    // the checks' to report.
    for (auto specifiers = 0; specifiers < 2; ++specifiers) {
        if (word(position) == "implicit" && !output.is_implicit) {
            const auto out = is_virtual_word(position + 1) ? position + 2 : position + 1;
            if (out + 1 >= end || token_at(out).text != "out" ||
                token_at(out + 1).text != "this") {
                add_diagnostic("invalid-implicit-parameter", diagnostic_severity::error,
                               token_at(position).span,
                               "only an 'out this' parameter may be declared implicit");
                return false;
            }
            output.is_implicit = true;
            ++position;
        }
        else if (is_virtual_word(position) &&
                 output.this_specifier == virtual_specifier::none) {
            const auto text = std::string{word(position)};
            if (is_virtual_word(position + 1)) {
                add_diagnostic(invalid_this_specifier_code, diagnostic_severity::error,
                               token_at(position + 1).span,
                               "a 'this' parameter takes one of virtual, override and final, "
                               "where final also overrides");
                return false;
            }
            auto receiver_position = position + 1;
            if (receiver_position < end && word(receiver_position) == "implicit") {
                ++receiver_position;
            }
            if (receiver_position < end && parameter_passing_style(token_at(receiver_position))) {
                ++receiver_position;
            }
            if (receiver_position >= end || token_at(receiver_position).text != "this") {
                add_diagnostic(invalid_this_specifier_code, diagnostic_severity::error,
                               token_at(position).span,
                               "only a 'this' parameter may be declared " + text);
                return false;
            }
            output.this_specifier = text == "virtual" ? virtual_specifier::virtual_function
                : text == "override" ? virtual_specifier::override_function
                                     : virtual_specifier::final_function;
            ++position;
        }
        else {
            break;
        }
    }
    if (const auto passing = parameter_passing_style(token_at(position))) {
        // In `forward: bool` the word is the passing style, so no name follows.
        if (position + 1 < end && token_at(position + 1).text == ":") {
            const auto& text = token_at(position).text;
            add_diagnostic(invalid_parameter_declaration_code, diagnostic_severity::error,
                           token_at(position).span,
                           "'" + text + "' begins a parameter as its passing style - a parameter "
                           "named '" + text + "' takes its passing style first, as in '" +
                           std::string{style} + " " + text + ": " + syntax_text(position + 2, end) + "'");
            return false;
        }
        output.passing = *passing;
        ++position;
    }
    if (position >= end) return false;

    if (word(position) == "forward_ref") {
        add_diagnostic("invalid-forward-ref-parameter", diagnostic_severity::error,
                       token_at(position).span,
                       "a parameter cannot be 'forward_ref', which is a return form only: "
                       "-> forward_ref _");
        return false;
    }

    const auto& name = token_at(position);
    const auto receiver = name.kind == token_kind::keyword &&
        (name.text == "this" || name.text == "that");
    if ((!is_declaration_name(name) || name.text.find("::") != std::string::npos) &&
        !receiver) {
        return false;
    }
    output.name = name.text;
    output.name_span = name.span;
    ++position;
    if (!receiver && position < end && token_at(position).text == "...") {
        output.is_variadic = true;
        // A body cannot initialize each element of an `out` pack.
        if (output.passing == passing_style::out) {
            add_diagnostic("out-parameter-pack", diagnostic_severity::error,
                           token_at(position).span, "an 'out' parameter cannot be a pack");
        }
        ++position;
    }

    // `name := value` has a deduced type and a default value.
    const auto missing_default = [&](std::size_t equals) {
        add_diagnostic(empty_default_argument_code, diagnostic_severity::error,
                       token_at(equals).span,
                       "expected a default argument after '" + token_at(equals).text + "'");
        return false;
    };
    // An `out` argument is the caller's object, which a default cannot name.
    const auto set_default = [&](std::size_t equals) {
        output.default_value = expression(syntax_text(equals + 1, end),
                                          token_at(equals + 1).span.begin);
        if (output.passing == passing_style::out) {
            add_diagnostic("out-parameter-default", diagnostic_severity::error,
                           token_at(equals).span,
                           "an 'out' parameter cannot have a default argument");
        }
    };
    // `x: int = 1;)`: a default ends at the `,` or `)`. The last `;` is
    // reported, as a function expression's body `:() = 1;` may end at the first.
    const auto diagnose_default = [&](std::size_t begin) {
        auto semicolon = end;
        find_top_level(begin, end, angle_rule::expression, [&](std::size_t at) {
            if (token_at(at).text == ";") semicolon = at;
            return false;
        });
        if (semicolon < end) {
            add_diagnostic(parameter_default_semicolon_code, diagnostic_severity::error,
                           token_at(semicolon).span,
                           "a default argument ends at the ',' or ')' after it - remove the ';'");
            return;
        }
        diagnose_juxtaposition(output.default_value, begin, end, false, true);
    };
    if (!receiver && position < end && token_at(position).text == ":=") {
        if (position + 1 == end) return missing_default(position);
        set_default(position);
        diagnose_default(position + 1);
        return true;
    }
    if (position < end) {
        if (token_at(position).text != ":") return false;
        if (receiver) {
            add_diagnostic("invalid-receiver-type", diagnostic_severity::error,
                           token_at(position).span,
                           "a 'this' or 'that' parameter knows its type; remove the ':'");
            return true;
        }
        ++position;
        const auto type_end = find_top_level(position, end, angle_rule::type,
            [&](std::size_t at) { return token_at(at).text == "="; });
        if (type_end + 1 == end) return missing_default(type_end);
        if (type_end > position) output.type = syntax_type(position, type_end, true);
        check_cpp1_auto(output.type, output.name, output.name + ": _");
        check_parameter_pack_type(output.type, output.name);
        check_function_parameter(output.type);
        if (type_end < end) set_default(type_end);
        // `x: T = name: U` initializes with a declaration rather than an expression.
        if (type_end + 2 < end && is_declaration_name(token_at(type_end + 1)) &&
            (token_at(type_end + 2).text == ":" || token_at(type_end + 2).text == ":=")) {
            add_diagnostic("parameter-initializer-not-expression", diagnostic_severity::error,
                           end < token_count() ? token_at(end).span : token_at(end - 1).span,
                           "parameter must be initialized with an expression");
        }
        else if (type_end < end) {
            diagnose_default(type_end + 1);
        }
    }
    return true;
}

auto token_cursor::strip_grouping(std::size_t& begin, std::size_t& end) const -> void {
    const auto keeps = [&] {
        return token_at(begin + 1).text == ":" ||
            (end > begin + 3 && parameter_passing_style(token_at(begin + 1)).has_value());
    };
    while (end > begin + 2 && token_at(begin).text == "(" && !keeps() &&
           bracket_close(*tokens_, begin, end) == end - 1 &&
           find_top_level(begin + 1, end - 1, angle_rule::expression,
               [&](std::size_t position) {
                   return token_at(position).text == "," || token_at(position).text == "...";
               }) == end - 1) {
        ++begin;
        --end;
    }
}

auto token_cursor::diagnose_top_level_comma(std::size_t begin, std::size_t end, angle_rule rule)
    -> bool {
    end = std::min(end, token_count());
    const auto items = top_level_items(begin, end, rule);
    if (items.size() < 2) return false;
    const auto comma = items.front().first == begin ? items.front().second : begin;
    add_diagnostic("top-level-comma", diagnostic_severity::error, token_at(comma).span,
                   "unexpected ',' - Cpp2 has no comma operator, and a declaration declares "
                   "one name; write each as its own statement");
    return true;
}

auto token_cursor::diagnose_pack_declaration(std::size_t name) -> bool {
    if (name + 2 >= token_count() || !is_declaration_name(token_at(name)) ||
        token_at(name + 1).text != "..." ||
        (token_at(name + 2).text != ":" && token_at(name + 2).text != ":=")) {
        return false;
    }
    add_diagnostic("pack-declaration", diagnostic_severity::error, token_at(name + 1).span,
                   "only a parameter or template parameter can be a pack, not '" +
                       token_at(name).text + "'");
    return true;
}

auto token_cursor::diagnose_unparenthesized_contract(std::size_t index) -> bool {
    if (index + 1 >= token_count()) return false;
    const auto& keyword = token_at(index);
    const auto& next = token_at(index + 1);
    if (keyword.kind != token_kind::identifier ||
        (keyword.text != "pre" && keyword.text != "post" && keyword.text != "assert") ||
        (next.kind != token_kind::identifier && next.kind != token_kind::integer_literal &&
         next.kind != token_kind::string_literal && next.kind != token_kind::character_literal &&
         next.text != "!" && next.text != "this" && next.text != "true" &&
         next.text != "false")) {
        return false;
    }
    add_diagnostic("unparenthesized-contract", diagnostic_severity::error, next.span,
                   "expected '(' before the contract condition - write '" + keyword.text +
                       "(condition)'");
    return true;
}

auto token_cursor::diagnose_statement_initializer(std::size_t index, bool body) -> bool {
    if (index + 1 >= token_count()) return false;
    const auto& first = token_at(index);
    const auto& next = token_at(index + 1).text;
    // `f: (x: int) -> int == pre(x > 0) = x;`: a contract, then the body's `=`.
    if (body && first.kind == token_kind::identifier && !first.escaped_identifier &&
        (first.text == "pre" || first.text == "post") && (next == "(" || next == "<")) {
        auto open = std::optional<std::size_t>{index + 1};
        if (next == "<") {
            open = template_list_close(index + 1, token_count(), false);
            if (open) ++*open;
        }
        const auto close = open && *open < token_count() && token_at(*open).text == "("
            ? bracket_close(*tokens_, *open, token_count()) : std::nullopt;
        if (close && *close + 1 < token_count() && token_at(*close + 1).text == "=") {
            add_diagnostic("contract-after-body", diagnostic_severity::error, first.span,
                           "a function's contracts go before the '=' or '==' that begins its "
                           "body, as 'f: (x: int) -> int " + first.text + "(x > 0) == x;'");
            return true;
        }
    }
    const auto statement = first.text == "assert" ? next == "(" || next == "<"
        : body && (first.text == "if" || first.text == "while" || first.text == "do" ||
                   (first.text == "for" && !experiment_enabled("comprehension")) ||
                   first.text == "try");
    if ((first.kind != token_kind::identifier && first.kind != token_kind::keyword) ||
        first.escaped_identifier || !statement) {
        return false;
    }
    add_diagnostic(statement_as_initializer_code, diagnostic_severity::error, first.span,
                   "'" + first.text + "' begins a statement, not an expression" +
                       (body ? " - a function body of statements is a block, as in '= { " +
                                   first.text + " ... }'"
                             : ""));
    return true;
}

auto token_cursor::diagnose_function_only(std::size_t index) -> bool {
    const auto& found = token_at(index);
    const auto contract = found.kind == token_kind::identifier &&
        (found.text == "pre" || found.text == "post") && index + 1 < token_count() &&
        (token_at(index + 1).text == "(" || token_at(index + 1).text == "<");
    if (!detail::is_exception_specifier(found.text) && !contract) return false;
    add_diagnostic("signature-on-object", diagnostic_severity::error, found.span,
                   contract ? "only a function can have a contract"
                            : "only a function can be declared '" + found.text + "'");
    return true;
}

auto token_cursor::diagnose_misplaced_access(std::size_t index) -> bool {
    const auto& value = token_at(index);
    if (value.kind != token_kind::keyword ||
        (value.text != "public" && value.text != "protected" && value.text != "private") ||
        !is_declaration_name(token_at(index + 1))) {
        return false;
    }
    add_diagnostic("misplaced-access", diagnostic_severity::error, value.span,
                   "an access-specifier is only allowed on a type-scope (member) declaration");
    return true;
}

auto token_cursor::diagnose_cpp1_declaration(std::size_t begin, std::size_t end, bool parameter)
    -> std::optional<std::size_t> {
    end = std::min(end, token_count());
    const auto text = [&](std::size_t at) -> std::string_view {
        return at < end ? std::string_view{token_at(at).text} : std::string_view{};
    };
    const auto word = [&](std::size_t at, std::string_view value) {
        return text(at) == value && !token_at(at).escaped_identifier;
    };
    // A parameter's passing style, or specifiers other than `const` and
    // `volatile`, which are part of the type.
    auto at = begin;
    const auto passing = parameter && at < end && parameter_passing_style(token_at(at))
        ? std::string{text(at++)} : std::string{};
    auto is_static = false;
    auto is_constexpr = false;
    auto is_typedef = false;
    for (;; ++at) {
        if (word(at, "static")) is_static = true;
        else if (word(at, "typedef") && !parameter) is_typedef = true;
        else if (word(at, "constexpr") || word(at, "constinit")) is_constexpr = true;
        else if (!word(at, "inline") && !word(at, "thread_local") && !word(at, "register") &&
                 !word(at, "extern") && !word(at, "mutable")) {
            break;
        }
    }
    const auto specified = at != begin + (passing.empty() ? 0 : 1);
    // A Cpp1 class or enumeration, `struct S { ... };`, `class S : B { };`,
    // `enum class E : int { ... };` or `union U;`.
    if (!parameter && (word(at, "struct") || word(at, "class") || word(at, "union") ||
                       word(at, "enum"))) {
        const auto key = text(at);
        auto declared = at + 1;
        if (key == "enum" && (word(declared, "class") || word(declared, "struct"))) ++declared;
        const auto& after = text(declared + 1);
        if (declared < end && is_declaration_name(token_at(declared)) &&
            (after == "{" || after == ":" || after == ";" || word(declared + 1, "final"))) {
            const auto& name_text = token_at(declared).text;
            add_diagnostic(cpp1_declaration_code, diagnostic_severity::error, token_at(begin).span,
                           key == "enum"
                               ? "to define an enumeration " + name_text + ", write '" + name_text +
                                     ": @enum type = { /* enumerators */ }'"
                           : key == "union"
                               ? "to define a union " + name_text + ", write '" + name_text +
                                     ": @union type = { /* alternatives */ }'"
                               : "to define a type " + name_text + ", write '" + name_text +
                                     ": type = { /* body */ }'");
            return declared;
        }
    }
    // The type: `const` and `volatile`, then a name, possibly qualified and
    // with template arguments, or the words of a Cpp1 fundamental type.
    const auto type = at;
    while (word(at, "const") || word(at, "volatile")) ++at;
    const auto cv = at != type;
    if (text(at) == "::") ++at;
    const auto first = at;
    const auto excluded = [&](std::size_t position) {
        const auto& value = token_at(position);
        return !value.escaped_identifier &&
            (detail::is_statement_word(value.text) || parameter_passing_style(value) ||
             value.text == "forward_ref" || value.text == "next" || value.text == "new" ||
             value.text == "delete" || value.text == "defer" || value.text == "unsafe" ||
             value.text == "typename" || value.text == "template" || value.text == "in" ||
             value.text == "this" || value.text == "that");
    };
    auto stars = false;
    while (at < end && (token_at(at).kind == token_kind::identifier ||
                        token_at(at).kind == token_kind::pointer_dereference) &&
           !excluded(at)) {
        const auto pointer = token_at(at).kind == token_kind::pointer_dereference;
        ++at;
        if (pointer) {
            stars = true;
            break;
        }
        if (text(at) == "<") {
            const auto close = angle_close(*tokens_, at, end);
            if (!close) return std::nullopt;
            at = *close + 1;
        }
        if (text(at) == "::") {
            ++at;
            continue;
        }
        // `unsigned long` and `long long` are one type.
        if (!is_cpp1_fundamental_word(token_at(at - 1).text) || at >= end ||
            !is_cpp1_fundamental_word(token_at(at).text)) {
            break;
        }
    }
    // A type ends with a name, not with `::` before a keyword, as in `std::move(a, b, c);`.
    if (at == first || text(at - 1) == "::") return std::nullopt;
    // A Cpp1 declarator: `const` and `volatile` after the type, `*`, `&` and `&&`.
    const auto declarator = at;
    while (at < end && (word(at, "const") || word(at, "volatile") || text(at) == "&" ||
                        text(at) == "&&" || text(at) == "const*" ||
                        (!text(at).empty() &&
                         text(at).find_first_not_of('*') == std::string_view::npos))) {
        ++at;
    }
    const auto name = at;
    // A Cpp1 structured binding, `auto [a, b] = value;`.
    if (!parameter && word(first, "auto") && declarator == first + 1 && text(name) == "[") {
        const auto close = bracket_close(*tokens_, name, end);
        const auto& after = close ? text(*close + 1) : std::string_view{};
        if (!(after == "=" || after == "{" || after == "(")) return std::nullopt;
        add_diagnostic(cpp1_declaration_code, diagnostic_severity::error, token_at(begin).span,
                       "a structured binding is Cpp1 - write '(" + syntax_text(name + 1, *close) +
                           ") := /* initializer */'");
        return name;
    }
    if (name >= end || !is_declaration_name(token_at(name)) ||
        (!token_at(name).escaped_identifier && detail::is_statement_word(text(name)))) {
        return std::nullopt;
    }
    const auto& next = text(name + 1);
    const auto parameters = next == "(" ? bracket_close(*tokens_, name + 1, end) : std::nullopt;
    const auto& after = parameters ? text(*parameters + 1) : std::string_view{};
    const auto function = after == "{" || after == "->" || after == "noexcept" ||
        after == "override" || (after == "const" && !token_at(*parameters + 1).escaped_identifier);
    // `T x;`, which a misspelled keyword also reads as, declares only where
    // the type is not one name.
    const auto plain = !specified && !cv && !stars && declarator == name &&
        name == first + 1 && text(first).find("::") == std::string_view::npos &&
        !is_fundamental_type_name(text(first)) && text(first) != "auto";
    if (parameter ? !(next.empty() || next == "=")
                  : !(next == "=" || next == "{" || next == "[" || next == "," || function ||
                      (parameters && after == ";") || (next == ";" && !plain))) {
        return std::nullopt;
    }
    // The Cpp2 spelling of the type, where `_` is Cpp1 `auto`.
    auto spelling = cpp1_declarator(type, name);
    auto cpp2 = spelling ? spelling->cpp2 : syntax_text(type, name);
    const auto reference = spelling && spelling->reference;
    constexpr auto deduced = std::string_view{"auto"};
    for (auto found = cpp2.find(deduced); found != std::string::npos; found = cpp2.find(deduced, found + 1)) {
        const auto bounded = [&](std::size_t position) {
            return position >= cpp2.size() ||
                (!std::isalnum(static_cast<unsigned char>(cpp2[position])) && cpp2[position] != '_');
        };
        if ((found == 0 || bounded(found - 1)) && bounded(found + deduced.size())) cpp2.replace(found, deduced.size(), "_");
    }
    const auto& declared = token_at(name).text;
    auto message = std::string{};
    if (is_typedef) {
        message = "'typedef' is Cpp1; a Cpp2 type alias is written '" + declared +
            ": type == " + cpp2 + ";'";
    }
    else if (parameter) {
        // `T&` is `inout`, `T&&` is `move`, and `const T&` is the default `in`.
        auto style = passing;
        if (reference && style.empty()) {
            if (spelling->written.ends_with("&&")) style = "move";
            else if (!drop_prefix(cpp2, const_qualifier)) style = "inout";
        }
        message = "to declare a parameter " + declared + ", write '" +
            (style.empty() ? "" : style + " ") + declared + ": " + cpp2 +
            (next == "=" ? " = " + syntax_text(name + 2, end) : std::string{}) + "'";
    }
    else if (function) {
        message = "to define a function " + declared + ", write '" + declared +
            ": (/* parameters */)" + (cpp2 == "void" ? "" : " -> " + cpp2) + " = { ... }'";
    }
    else if (next == "[") {
        const auto close = bracket_close(*tokens_, name + 1, end);
        const auto size = close ? syntax_text(name + 2, *close) : std::string{};
        message = "C-style arrays are not allowed - to define an array " + declared +
            ", write '" + declared + ": std::array<" + cpp2 + ", " +
            (size.empty() ? "/* size */" : size) + "> = /* initializer */'";
    }
    else {
        const auto deduced = cpp2 == "_";
        const auto prefix = std::string{is_static ? "static " : ""} + declared;
        // `const int c = 1;` keeps its one initializer; a reference's would copy.
        auto stop = name + 2;
        while (stop < end && text(stop) != ";" && text(stop) != ",") {
            const auto close = detail::is_open_bracket(text(stop))
                ? bracket_close(*tokens_, stop, end) : std::nullopt;
            stop = close ? *close + 1 : stop + 1;
        }
        auto written = next == "=" && name + 2 < stop && !reference && text(stop) != ","
            ? syntax_text(name + 2, stop) : std::string{};
        const auto initializer = written.empty() ? std::string{"/* initializer */"} : written;
        const auto constant = written.empty() ? std::string{"/* value */"} : written;
        const auto value = is_constexpr ? " == " + constant : " = " + initializer;
        const auto form = deduced ? prefix + (is_constexpr ? " :== " + constant
                                                           : " := " + initializer)
                                  : prefix + ": " + cpp2 + value;
        message = std::string{"to define "} +
            (is_constexpr ? "a compile-time constant " : "a variable ") + declared +
            (deduced ? " with deduced type" : " of type " + cpp2) + ", write '" + form + "'";
        if (reference) {
            message += " - Cpp2 has no reference variables; to refer to an object, take its "
                "address, as '" + declared + (deduced ? " := obj&'" : ": *" + cpp2 + " = obj&'");
        }
    }
    add_diagnostic(cpp1_declaration_code, diagnostic_severity::error, token_at(begin).span,
                   message);
    return name;
}

auto token_cursor::diagnose_cpp1_specifier(std::size_t index) -> bool {
    if (index + 2 >= token_count()) return false;
    const auto& value = token_at(index);
    const auto& word = value.text;
    const auto is = [&](std::initializer_list<std::string_view> words) {
        return std::find(words.begin(), words.end(), word) != words.end();
    };
    const auto base = token_at(index + 1).kind == token_kind::keyword &&
        token_at(index + 1).text == "this";
    if (value.escaped_identifier ||
        !is({"const", "volatile", "constexpr", "consteval", "constinit", "virtual", "override",
             "final", "explicit", "inline", "extern", "mutable", "friend", "thread_local",
             "register"}) ||
        (!is_declaration_name(token_at(index + 1)) && !base) ||
        (token_at(index + 2).text != ":" && token_at(index + 2).text != ":=")) {
        return false;
    }
    const auto quoted = "'" + word + "'";
    add_diagnostic(cpp1_specifier_code, diagnostic_severity::error, value.span,
        base && word == "virtual"
            ? std::string{"a base 'this: Base' is not virtual - Cpp2 has no virtual bases"}
        : base
            ? quoted + " is a Cpp1 specifier, which a base 'this: Base' does not take"
        : is({"const", "volatile"})
            ? quoted + " is part of a type, written after the ':', as '" +
                token_at(index + 1).text + ": " + word + " " +
                (token_at(index + 2).text == ":=" || token_at(index + 3).text == "="
                     ? std::string{"_ = value'"}
                 : token_at(index + 3).kind == token_kind::identifier ||
                         token_at(index + 3).kind == token_kind::keyword
                     ? token_at(index + 3).text + "'"
                     : std::string{"T'"})
        : is({"constexpr", "consteval", "constinit"})
            ? quoted + " is not Cpp2 - '==' declares a compile-time constant or function, "
              "as 'x: int == 1;'"
        : is({"virtual", "override"})
            ? quoted + " is written on a member function's 'this' parameter, as 'f: (" + word +
                " this)'"
        : word == "final"
            ? std::string{"'final' is written on a type after its ':', as 'S: final type', or "
                          "on a member function's 'this' parameter, as 'f: (final this)'"}
        : word == "explicit"
            ? std::string{"a constructor is explicit unless its 'this' is 'implicit', as "
                          "'operator=: (implicit out this, x: int)'"}
            : quoted + " is a Cpp1 specifier, which a Cpp2 declaration does not take");
    return true;
}

auto token_cursor::diagnose_list_range(const parsed_expression& range, std::size_t begin,
                                      std::size_t end) -> bool {
    const auto& tree = range.tree();
    const auto item = find_list_range_item(tree, true);
    if (!item) return false;
    add_diagnostic(deduced_list_code, diagnostic_severity::error,
                   token_at(tree_token_position(tree, *item, begin, end).value_or(begin)).span,
                   std::string{list_range_item_message});
    return true;
}

auto token_cursor::tree_token_position(const expression_text& tree, std::size_t index,
                                       std::size_t begin, std::size_t end) const
    -> std::optional<std::size_t> {
    end = std::min(end, token_count());
    // The tree and the lexer spell the same characters in different tokens: the
    // lexer joins `p*`, `a::b`, `>=` and `>>`, and splits `..<`. A local
    // declaration's text spells its `:=` as `=` and `x: T =` as `x =`.
    {
        auto position = begin;
        auto offset = std::size_t{0};
        const auto next_character = [&] {
            while (position < end && offset == token_at(position).text.size()) {
                ++position;
                offset = 0;
            }
            return position < end;
        };
        auto aligned = true;
        for (auto at = std::size_t{0}; aligned && at < index; ++at) {
            for (const auto character : tree.tokens[at].text) {
                if (!next_character()) {
                    aligned = false;
                    break;
                }
                const auto& written = token_at(position).text;
                if (written[offset] == character) {
                    ++offset;
                    continue;
                }
                if (at == 1 && character == '=' && offset == 0 &&
                    (written == ":=" || written == ":")) {
                    while (position < end && token_at(position).text != ":=" &&
                           token_at(position).text != "=") {
                        ++position;
                    }
                    if (position < end) {
                        offset = token_at(position).text.size();
                        continue;
                    }
                }
                aligned = false;
                break;
            }
        }
        if (aligned && next_character()) return position;
    }
    // Otherwise by its ordinal among the tokens of its spelling. The lexer joins
    // a qualified name into one token, named by its first part, and a name and a
    // `*` after it, `p*`, into one token.
    const auto& target = tree.tokens[index].text;
    const auto counted = [&](std::size_t at) {
        return tree.tokens[at].text == target && (at == 0 || tree.tokens[at - 1].text != "::");
    };
    auto ordinal = std::size_t{0};
    for (auto at = std::size_t{0}; at < index; ++at) ordinal += counted(at) ? 1 : 0;
    // A local declaration's text spells its `:=` as `=`, and the expression
    // lexer reads `:=` as `:` `=`.
    const auto split = std::ranges::any_of(tree.tokens, [&](const expression_token& token) {
        return &token != &tree.tokens.back() && token.text == ":" && (&token + 1)->text == "=" &&
            (&token + 1)->leading.empty();
    });
    const auto matches = [&](std::string_view text) {
        return text == target || (text == ":=" && (target == "=" || (target == ":" && split))) ||
            (text.starts_with(target) && text.substr(target.size()).starts_with("::"));
    };
    for (auto position = begin; position < end; ++position) {
        const auto& found = token_at(position);
        if (found.kind == token_kind::pointer_dereference) {
            const auto name = std::string_view{found.text}.substr(0, found.text.size() - 1);
            if ((target == name || target == "*") && ordinal-- == 0) return position;
            continue;
        }
        if (matches(found.text) && ordinal-- == 0) return position;
    }
    return std::nullopt;
}

auto token_cursor::expression_end(std::size_t begin, std::size_t end) const -> std::size_t {
    const auto value = expression(syntax_text(begin, end));
    const auto& tree = value.tree();
    auto found = find_juxtaposed_operand(tree);
    const auto unparsed = find_unparsed_tokens(tree);
    if (!unparsed.empty() && (!found || unparsed.front() < *found)) found = unparsed.front();
    if (!found) return end;
    return tree_token_position(tree, *found, begin, end).value_or(end);
}

// Each binding of a condition must be a name, bound once
// in the text, and its pattern test an operand of the top-level `&&` chain
// of an `if` or `while` condition.
auto token_cursor::check_pattern_tests(const parsed_expression& value, std::size_t begin,
                                       std::size_t end,
                                       std::vector<statement::binding>* bindings) -> void {
    const auto& tree = value.tree();
    const auto& tokens = tree.tokens;
    auto operands = std::vector<const cppfrontier::expression*>{};
    if (bindings != nullptr && tree.root.children.size() == 1) {
        const auto& whole = tree.root.children.front();
        const auto chain = whole.kind == expression_kind::binary &&
            tokens[whole.children.front().last].text == "&&";
        if (!chain) operands.push_back(&whole);
        for (const auto& operand : whole.children) {
            if (chain) operands.push_back(&operand);
        }
    }
    // The written token of the tree's token `index`.
    const auto written_at = [&](std::size_t index) -> const token& {
        return token_at(tree_token_position(tree, index, begin, end).value_or(begin));
    };
    auto names = std::vector<std::string_view>{};
    const auto invalid = [&](std::size_t index, const std::string& message) {
        add_diagnostic("invalid-condition-binding", diagnostic_severity::error,
                       written_at(index).span, message);
    };
    const auto bind = [&](const cppfrontier::expression& name, bool allowed) {
        const auto& text = tokens[name.first].text;
        if (name.kind != expression_kind::name || name.last != name.first + 1) {
            invalid(name.first, "a destructuring lists names and '_', as in 'is T(a, _)'");
            return;
        }
        if (text == "_") return;
        const auto& written = written_at(name.first);
        if (!is_declaration_name(written)) {
            invalid(name.first, "'" + text + "' cannot be bound - a binding must be a name");
            return;
        }
        if (std::find(names.begin(), names.end(), text) != names.end()) {
            invalid(name.first, "'" + text + "' is bound twice in a condition");
            return;
        }
        names.push_back(text);
        if (allowed) bindings->push_back({text, written.span, invalid_symbol});
    };
    const auto walk = [&](const auto& self, const cppfrontier::expression& node) -> void {
        for (const auto& child : node.children) self(self, child);
        if (node.kind != expression_kind::pattern_test) return;
        const auto allowed = std::find(operands.begin(), operands.end(), &node) != operands.end();
        if (!allowed) {
            add_diagnostic("condition-binding-position", diagnostic_severity::error,
                           written_at(node.op).span,
                           "a pattern test that binds names must be an operand of the "
                           "top-level '&&' chain of an 'if' or 'while' condition");
        }
        const auto parts = inspect_alternative_of(tokens, node.children[1]);
        if (parts.destructuring != nullptr) {
            if (parts.destructuring->children.empty()) {
                invalid(parts.destructuring->first,
                        "a destructuring lists one or more names and '_'");
            }
            for (const auto& item : parts.destructuring->children) bind(item, allowed);
        }
        if (parts.binding != nullptr) {
            binding_operators_.push_back(written_at(parts.binding->first - 1).span);
            if (tokens[parts.binding->first].text == "_") {
                invalid(parts.binding->first, "'as _' binds nothing - remove it");
            }
            else {
                bind(*parts.binding, allowed);
            }
        }
    };
    walk(walk, tree.root);
}

// The type of a typed value `:T = v`, which is not deduced nor a pointer to a
// deduced type, and an inspect's result type `-> T {`, take the checks of a
// declared type. The tree's text may differ from the
// source's around the expression, so each type is found as the next `: T =`
// or `-> T {` in the source with its spelling.
auto token_cursor::check_typed_values(const parsed_expression& value, std::size_t begin,
                                      std::size_t end) -> void {
    const auto& tree = value.tree();
    end = std::min(end, token_count());
    auto from = begin;
    // The type `type` spelled after `open` and before one of `closes`.
    const auto check = [&](const cppfrontier::expression& type, std::string_view open,
                           std::initializer_list<std::string_view> closes)
        -> std::optional<type_id> {
        auto spelling = std::string{};
        for (auto at = type.first; at < type.last; ++at) spelling += tree.tokens[at].text;
        for (auto opener = from; opener < end; ++opener) {
            if (token_at(opener).text != open) continue;
            auto written = std::string{};
            auto at = opener + 1;
            while (at < end && written.size() < spelling.size()) written += token_at(at++).text;
            if (written != spelling || at >= end ||
                std::ranges::find(closes, token_at(at).text) == closes.end()) {
                continue;
            }
            from = at;
            return syntax_type(opener + 1, at);
        }
        return std::nullopt;
    };
    const auto walk = [&](const auto& self, const cppfrontier::expression& node) -> void {
        if (node.kind == expression_kind::typed_value) {
            const auto checked = check(node.children[0], ":", {"="});
            if (checked && checked->core().kind == type_kind::deduced) {
                add_diagnostic("deduced-typed-value", diagnostic_severity::error,
                               checked->span,
                               "an unnamed object cannot have a deduced type - write its type, "
                               "as in ':int = 1', or name the object");
            }
        }
        else if (node.kind == expression_kind::inspect) {
            check(node.children[1], "->", {"{"});
        }
        // A requires-expression parameter `inout a: T` is a Cpp2 parameter.
        else if (node.kind == expression_kind::parameter) {
            if (auto checked = check(node.children[0], ":", {",", ")"})) {
                auto declared = parameter{};
                if (node.op != node.first) {
                    declared.passing = parameter_passing_style(
                        token{token_kind::identifier, tree.tokens[node.first].text, {}})
                        .value_or(passing_style::in);
                }
                declared.type = *std::move(checked);
                check_parameter_qualifiers(declared);
            }
        }
        for (const auto& child : node.children) self(self, child);
    };
    walk(walk, tree.root);
}

auto token_cursor::check_template_arguments(const parsed_expression& value, std::size_t begin,
                                            std::size_t end) -> bool {
    const auto& tree = value.tree();
    const auto reported = diagnostic_count();
    const auto walk = [&](const auto& self, const cppfrontier::expression& node) -> void {
        if (node.kind != expression_kind::name || node.children.empty()) {
            for (const auto& child : node.children) self(self, child);
            return;
        }
        // The name read as a type, whose arguments' own names are checked with it.
        const auto first = tree_token_position(tree, node.first, begin, end);
        const auto last = tree_token_position(tree, node.last - 1, begin, end);
        if (!first || !last || *last < *first || detail::angle_closes(token_at(*last).text) == 0) {
            return;
        }
        check_type_arguments(parse_type(syntax_text(*first, *last + 1),
                                        {token_at(*first).span.begin, token_at(*last).span.end},
                                        grammar()),
                             *first, *last + 1);
    };
    walk(walk, tree.root);
    return diagnostic_count() != reported;
}

auto token_cursor::in_unsafe_block(source_position at) const -> bool {
    const auto key = [](source_position value) { return std::pair{value.line, value.column}; };
    return std::ranges::any_of(unsafe_blocks_, [&](const source_span& block) {
        return key(block.begin) <= key(at) && key(at) < key(block.end);
    });
}

auto token_cursor::diagnose_juxtaposition(const parsed_expression& value, std::size_t begin,
                                          std::size_t end, bool statement, bool list,
                                          std::vector<statement::binding>* bindings, bool evaluated) -> bool {
    if (diagnose_incomplete_function_expression(begin, end)) return true;
    check_pattern_tests(value, begin, end, bindings);
    check_typed_values(value, begin, end);
    const auto& tree = value.tree();
    // A name declared as a pack parameter `xs...: T` before the expression.
    const auto is_pack = [&](std::string_view name) {
        for (auto at = std::min(begin, token_count()); at-- > 0;) {
            if (token_at(at).text == name && at + 2 < token_count() &&
                token_at(at + 1).text == "..." && token_at(at + 2).text == ":") {
                return true;
            }
        }
        return false;
    };
    const auto problem = find_expression_problem(
        tree, {.statement = statement, .list = list,
               .checks_pointers = !in_unsafe_block(token_at(begin).span.begin),
               .evaluated = evaluated, .is_pack = is_pack});
    // Validation reports each `@`, and each `?` without the `try-operator` experiment.
    if (!problem) return check_template_arguments(value, begin, end);
    if (problem->word == "@" || (problem->word == "?" && !experiment_enabled("try-operator"))) {
        return false;
    }
    end = std::min(end, token_count());
    const auto as_written = [&](std::string text) {
        const auto word_at = [&](std::size_t at) {
            return at < text.size() && (std::isalnum(static_cast<unsigned char>(text[at])) != 0 ||
                                        text[at] == '_');
        };
        for (auto at = begin; at < end; ++at) {
            const auto& renamed = token_at(at).text;
            const auto written = quoted(token_at(at));
            if (renamed.empty() || written == renamed) continue;
            for (auto found = text.find(renamed); found != std::string::npos;
                 found = text.find(renamed, found)) {
                if ((found == 0 || !word_at(found - 1)) && !word_at(found + renamed.size())) {
                    text.replace(found, renamed.size(), written);
                    found += written.size();
                }
                else {
                    found += renamed.size();
                }
            }
        }
        return text;
    };
    auto word = problem->word;
    auto span = token_at(begin).span;
    if (const auto position = tree_token_position(tree, problem->token, begin, end)) {
        const auto& found = token_at(*position);
        span = found.span;
        // The `*` of a joined `p*`.
        if (word == "*" && found.kind == token_kind::pointer_dereference) {
            span.begin.column = span.end.column - 1;
        }
        else if (word == tree.tokens[problem->token].text) {
            word = quoted(found);
        }
        // A fault in an interpolation of a literal, at its offset in the literal
        // as the tree spells it. Where function expressions or captures were
        // renamed, the text before the first rename and after the last is as
        // written.
        const auto written = quoted(found);
        const auto& spelled = tree.tokens[problem->token].text;
        const auto offset = problem->offset
            ? detail::written_offset(written, spelled, *problem->offset) : std::nullopt;
        if (offset) {
            const auto advance = [](source_position position, std::string_view text) {
                for (const auto value : text) {
                    position.column = value == '\n' ? 1 : position.column + 1;
                    if (value == '\n') ++position.line;
                }
                return position;
            };
            span.begin = advance(found.span.begin, std::string_view{written}.substr(0, *offset));
            span.end = advance(span.begin, word);
        }
    }
    // Text the lexer could not tokenize has its own diagnostic.
    if (problem->code == incomplete_expression_code && has_unlexed_text(begin, end)) return true;
    // Cpp2 has no `->` member access.
    if (problem->word == "->") {
        add_diagnostic("cpp1-member-arrow", diagnostic_severity::error, span,
                       "'->' is not Cpp2 dereference syntax - write '*.' instead");
        return true;
    }
    const auto line = span.begin.line;
    add_diagnostic(problem->code, diagnostic_severity::error, span, problem->message({std::move(word), line, as_written}));
    return true;
}

auto token_cursor::check_cpp1_auto(const type_id& type, std::string_view name,
                                   std::string_view replacement) -> void {
    // `auto` under `*` and `const`, as in `* auto`, is Cpp1 too.
    const auto* pointee = &type;
    while ((pointee->kind == type_kind::pointer || pointee->kind == type_kind::constant) &&
           pointee->children.size() == 1) {
        pointee = &pointee->children.front();
    }
    if (pointee != &type && pointee->is_cpp1_auto()) {
        auto written = type.text;
        constexpr auto deduced = std::string_view{"auto"};
        written.replace(written.rfind(deduced), deduced.size(), "_");
        add_diagnostic(cpp1_auto_type_code, diagnostic_severity::error, pointee->span,
                       "Cpp2 writes deduced types with '_', as in '" + written +
                           "'; replace the explicit 'auto' on '" + std::string{name} + "'");
        return;
    }
    if (!type.is_cpp1_auto()) return;
    add_diagnostic(cpp1_auto_type_code, diagnostic_severity::error, type.span,
                   "Cpp2 writes deduced types as '" + std::string{replacement} +
                       "'; remove the explicit 'auto' on '" + std::string{name} + "'");
}

auto token_cursor::add_wildcard_name_diagnostic(source_span name_span) -> void {
    add_diagnostic("wildcard-name", diagnostic_severity::error, name_span,
                   "'_' (wildcard) may not be the name of a function, type or namespace alias - "
                   "it may only be used as the name of an anonymous object, object alias, or "
                   "namespace");
}

auto token_cursor::check_anonymous_object(std::string_view name, const type_id& type,
                                          source_span name_span) -> void {
    if (name != "_" || !type.core().is_wildcard()) return;
    add_diagnostic("anonymous-object", diagnostic_severity::error, name_span,
                   "an object can have an anonymous name or an anonymous type, but not both "
                   "at the same time (rationale: if '_ := f();' were allowed to keep the "
                   "returned object alive, that syntax would be dangerously close to "
                   "'_ = f();' to discard the returned object, and such importantly opposite "
                   "meanings deserve more than a one-character typo distance; and explicit "
                   "discarding gets the nice syntax because it's likely more common)");
}

auto token_cursor::diagnose_block_initializer(std::size_t open, source_span name)
    -> std::optional<std::size_t> {
    if (open >= token_count() || token_at(open).text != "{") return std::nullopt;
    const auto close = bracket_close(*tokens_, open, token_count());
    if (!close) return std::nullopt;
    for (auto position = open + 1; position < *close; ++position) {
        if (token_at(position).text == ";") {
            add_diagnostic("object-initializer-not-expression", diagnostic_severity::error,
                           name, "an object initializer must be an expression");
            return close;
        }
    }
    return std::nullopt;
}

// A `const` type is only for a `copy` parameter: `in` is always const, and
// `inout`, `out`, `move` and `forward` must be able to change their argument
// or pass along its constness. A `forward` parameter is `auto&&`, which
// cannot be a pointer whose pointee is deduced.
auto token_cursor::check_parameter_qualifiers(const parameter& value) -> void {
    if (value.passing == passing_style::forward && value.type.kind == type_kind::pointer &&
        value.type.core().is_wildcard()) {
        add_diagnostic("forward-deduced-pointer", diagnostic_severity::error, value.type.span,
                       "a 'forward' parameter cannot have the deduced pointer type '" +
                           value.type.text + "', since Cpp1 has no forwarding reference to a "
                           "pointer - pass the pointer 'in', or write 'forward " + value.name +
                           ": _'");
        return;
    }
    if (value.type.kind != type_kind::constant || value.passing == passing_style::copy) return;
    const auto message = [&]() -> std::string {
        switch (value.passing) {
        case passing_style::in:
        case passing_style::in_ref:
            return "an 'in' parameter is always const, 'const' isn't needed and isn't allowed";
        case passing_style::inout:
            return "an 'inout' parameter can't be const; a const parameter is 'in'";
        case passing_style::out:
            return "an 'out' parameter can't be const, since the function initializes it";
        case passing_style::move:
            return "a 'move' parameter can't be const, since the function moves from it";
        default:
            return "a 'forward' parameter can't be const, since it passes along the "
                   "argument's constness";
        }
    }();
    add_diagnostic("const-parameter", diagnostic_severity::error, value.type.span, message);
}

auto token_cursor::template_parameters(std::size_t& index,
                                       std::vector<template_parameter>& output) -> bool {
    if (index >= token_count() || token_at(index).text != "<") return false;
    const auto open = index;
    auto close = angle_close(*tokens_, open, token_count());
    // `<N: int = 1;>`: a default ends at the `,` or `>` after it, so a `;`
    // before either is reported and the list read without it.
    auto semicolon = std::optional<std::size_t>{};
    if (!close) {
        auto depth = std::size_t{0};
        auto in_default = false;
        for (auto position = open; position < token_count(); ++position) {
            const auto& text = token_at(position).text;
            if (detail::is_open_bracket(text)) {
                const auto group = bracket_close(*tokens_, position, token_count());
                if (!group) break;
                position = *group;
            }
            else if (text == "<") ++depth;
            else if (const auto count = detail::angle_closes(text); count != 0) {
                if (count >= depth) break;
                depth -= count;
            }
            else if (depth == 1 && (text == "=" || text == ":=" || text == ",")) in_default = text != ",";
            else if (text == ";") {
                const auto after = detail::angle_closes(token_at(position + 1).text);
                if (in_default && depth == 1 && (after == 1 || token_at(position + 1).text == ",")) {
                    semicolon = position;
                    close = angle_close(*tokens_, position + 1, token_count());
                    if (after == 1) close = position + 1;
                }
                break;
            }
            else if (detail::is_close_bracket(text)) break;
        }
        if (close) {
            add_diagnostic(parameter_default_semicolon_code, diagnostic_severity::error,
                           token_at(*semicolon).span,
                           "a default argument ends at the ',' or '>' after it - remove the ';'");
        }
    }
    if (!close) {
        add_diagnostic(unterminated_template_parameters_code, diagnostic_severity::error,
                       token_at(open).span, "expected '>' to close template parameter list");
        return false;
    }
    auto position = open + 1;
    auto parsed = template_parameter{};
    auto kind_begin = std::optional<std::size_t>{};
    auto default_begin = std::optional<std::size_t>{};
    auto default_token = std::optional<std::size_t>{};
    auto name_token = std::optional<std::size_t>{};
    auto parameter_text = [&](std::size_t begin, std::size_t end) {
        auto text = syntax_text(begin, end);
        if (end == *close && token_at(*close).text.size() > 1) {
            text.append(token_at(*close).text.size() - 1, '>');
        }
        return text;
    };
    // The text of [begin, end) as a type, written where its tokens are.
    auto parameter_type = [&](std::size_t begin, std::size_t end) {
        auto result = parse_type(parameter_text(begin, end),
                                 {token_at(begin).span.begin, token_at(end - 1).span.end},
                                 grammar());
        check_type_arguments(result, begin, end);
        return result;
    };
    auto flush = [&] {
        if (parsed.name.empty()) return;
        const auto kind_end = default_token.value_or(position);
        if (kind_begin && kind_end > *kind_begin &&
            !(kind_end == *kind_begin + 1 && token_at(*kind_begin).kind == token_kind::keyword &&
              token_at(*kind_begin).text == "type")) {
            check_type_tokens(*kind_begin, kind_end);
            parsed.type = parameter_type(*kind_begin, kind_end);
            // `T: A & B` or `T: A | B` (experiment `type-operators`) constrains
            // a type parameter.
            check_type_operators(parsed.type, parsed.type.is_operator());
            if (parsed.type.is_operator()) parsed.constraint = std::exchange(parsed.type, {});
            else check_type_parts(parsed.type, true, true);
            check_cpp1_auto(parsed.type, parsed.name, parsed.name + ": _");
            check_parameter_pack_type(parsed.type, parsed.name);
            check_function_parameter(parsed.type);
        }
        if (default_begin && *default_begin == position) {
            add_diagnostic(empty_default_argument_code, diagnostic_severity::error,
                           token_at(*default_token).span,
                           "expected a default argument after '" + token_at(*default_token).text + "'");
        }
        if (default_begin && *default_begin < position) {
            // A default that can only be a type, as in `T: C = int`, makes `C` a concept.
            const auto default_kind =
                parse_type(parameter_text(*default_begin, position), {}, grammar()).kind;
            if (parsed.is_type_parameter() ||
                (parsed.type.kind == type_kind::name &&
                 (default_kind == type_kind::fundamental || default_kind == type_kind::pointer ||
                  default_kind == type_kind::constant || default_kind == type_kind::function))) {
                check_type_tokens(*default_begin, position);
                parsed.default_type = parameter_type(*default_begin, position);
                check_type_operators(parsed.default_type, false);
                check_type_parts(parsed.default_type, false, true);
            }
            else {
                parsed.default_value = expression(parameter_text(*default_begin, position),
                                                  token_at(*default_begin).span.begin);
                diagnose_juxtaposition(parsed.default_value, *default_begin, position, false,
                                       true);
            }
        }
        if (name_token && token_at(*name_token).text == "_") parsed.name.clear();
        output.push_back(std::move(parsed));
        parsed = template_parameter{};
        kind_begin.reset();
        default_begin.reset();
        default_token.reset();
        name_token.reset();
    };
    while (position < *close) {
        const auto& current = token_at(position);
        if (position == semicolon) {
            flush();
            position += token_at(position + 1).text == "," ? 2 : 1;
            continue;
        }
        if (current.text == ",") {
            if (parsed.name.empty()) {
                add_diagnostic(invalid_template_parameter_code, diagnostic_severity::error,
                               current.span, "expected a template parameter name");
                return false;
            }
            flush();
            ++position;
            continue;
        }
        // `N := 3` is `N: _ = 3`.
        const auto deduced = current.text == ":=" && !kind_begin && !default_begin && !parsed.name.empty();
        if (deduced) parsed.type = parse_type("_", current.span, grammar());
        if ((current.text == "=" || deduced) && !default_begin) {
            default_token = position;
            default_begin = position + 1;
            ++position;
            continue;
        }
        if (current.text == ":" && !default_begin) {
            kind_begin = position + 1;
            ++position;
            // `C: <T> type` would declare a template template parameter.
            if (position < *close && token_at(position).text == "<") {
                add_diagnostic("template-template-parameter", diagnostic_severity::error,
                               token_at(position).span,
                               "template template parameters are not supported - write this "
                               "template in Cpp1, or take a type, '" + parsed.name +
                                   ": type', and pass an instantiated one such as "
                                   "'std::vector<int>'");
                return false;
            }
            continue;
        }
        // Before its `:` or `=`, a parameter is a name and an optional `...`.
        if (!kind_begin && !default_begin) {
            if (parsed.name.empty() && current.kind == token_kind::identifier &&
                !current.escaped_identifier && is_fundamental_type_keyword(current.text)) {
                add_diagnostic(cpp1_keyword_name_code, diagnostic_severity::error, current.span,
                               "'" + current.text +
                                   "' is a fundamental type, so it cannot be declared as a name");
                return false;
            }
            if (!parsed.name.empty() || !is_declaration_name(current)) {
                // `typename T` or `class T`, which Cpp2 writes `T` or `T: type`.
                const auto& next = token_at(position + 1);
                const auto cpp1 = parsed.name.empty() && !current.escaped_identifier &&
                    (current.text == "typename" || current.text == "class") &&
                    position + 1 < *close && is_declaration_name(next);
                add_diagnostic(invalid_template_parameter_code, diagnostic_severity::error,
                               current.span, cpp1
                                   ? "'" + current.text + " " + next.text + "' is Cpp1 - write '<" +
                                         next.text + ">' or '<" + next.text + ": type>'"
                                 : parsed.name.empty()
                                   ? "expected a template parameter name"
                                   : "expected ':', '=' or ',' after template parameter '" +
                                         parsed.name + "'");
                return false;
            }
            parsed.name = current.text;
            parsed.name_span = current.span;
            name_token = position;
            if (position + 1 < *close && token_at(position + 1).text == "...") {
                parsed.is_variadic = true;
                ++position;
            }
            ++position;
            continue;
        }
        // A nested bracket or template list; `>>` may also close this list.
        const auto group_close = detail::is_open_bracket(current.text)
            ? bracket_close(*tokens_, position, *close)
            : current.text == "<" ? angle_close(*tokens_, position, *close + 1)
                                  : std::optional<std::size_t>{};
        if (group_close) {
            position = std::min(*group_close + 1, *close);
            continue;
        }
        ++position;
    }
    flush();
    // `T: C<T>` and `T: C<U>, U` become a requirement, since a Cpp1 template
    // head declares a parameter after its constraint.
    for (auto parameter = output.begin(); parameter != output.end(); ++parameter) {
        if (parameter->type.kind == type_kind::name && !arguments_of(parameter->type).empty() &&
            std::any_of(parameter, output.end(), [&](const template_parameter& other) {
                return !other.name.empty() && mentions_name(parameter->type, other.name);
            })) {
            parameter->constraint = std::exchange(parameter->type, {});
        }
    }
    if (output.empty()) {
        add_diagnostic("empty-template-parameter-list", diagnostic_severity::error,
                       token_at(open).span, "template parameter list must not be empty");
        return false;
    }
    // A `>>` also closes the lists that end the last parameter, as in
    // `<T: type = std::vector<int>>`; a `>` beyond those, or one after the
    // list, `<T> >`, is stray.
    auto lists = std::size_t{1};
    for (auto position = open + 1; position < *close; ++position) {
        if (token_at(position).text == "<" && angle_close(*tokens_, position, token_count()) == close) {
            ++lists;
        }
    }
    const auto stray = detail::angle_closes(token_at(*close).text) > lists ? *close
        : *close + 1 < token_count() && detail::angle_closes(token_at(*close + 1).text) != 0
        ? *close + 1
        : token_count();
    if (stray < token_count()) {
        add_diagnostic(invalid_template_parameter_code, diagnostic_severity::error,
                       token_at(stray).span, std::string{stray_template_close_message});
        return false;
    }
    index = *close + 1;
    return true;
}

auto token_cursor::contract(std::size_t& index, contract_clause& output,
                            std::vector<function_contract::capture>* captures) -> bool {
    const auto& keyword = token_at(index);
    output.begin = keyword.span.begin;
    // Whether a list in [begin, end) has an empty item, as `(, c)` or `<g, , f>`;
    // a trailing comma ends the list.
    const auto has_empty_item = [&](std::size_t begin, std::size_t end) {
        for (auto item = begin; item < end;) {
            const auto comma = find_top_level(item, end, angle_rule::expression,
                [&](std::size_t position) { return token_at(position).text == ","; });
            if (comma >= end || token_at(comma).text != ",") return false;
            if (comma == item) return true;
            item = comma + 1;
        }
        return false;
    };
    auto open = index + 1;
    // The group and flags, with whether `>>` also closes the last one's own list.
    auto group_items = std::vector<std::pair<std::size_t, std::size_t>>{};
    auto joined_close = false;
    if (token_at(open).text == "<") {
        const auto close = angle_close(*tokens_, open, token_count());
        // `>>` also closes the last item's own list, as in `pre<group<T>>`.
        const auto closer = close ? std::string_view{token_at(*close).text} : "";
        const auto closes_inner_list = [&] {
            for (auto position = open + 1; position < *close; ++position) {
                if (token_at(position).text == "<" &&
                    angle_close(*tokens_, position, token_count()) == close) {
                    return true;
                }
            }
            return false;
        };
        if (closer != ">" && (closer != ">>" || !closes_inner_list())) {
            add_diagnostic(invalid_contract_code, diagnostic_severity::error,
                           close ? token_at(*close).span : keyword.span,
                           "expected '>' after the contract group");
            return false;
        }
        if (*close == open + 1 || has_empty_item(open + 1, *close)) {
            add_diagnostic(invalid_contract_code, diagnostic_severity::error, token_at(open).span,
                           "expected '" + keyword.text + "<group>' or '" + keyword.text +
                               "<group, flags...>'");
            return false;
        }
        group_items = top_level_items(open + 1, *close);
        joined_close = closer == ">>";
        open = *close + 1;
        // `pre<g, x > 0>(c)` closes the list at the flag's `>`, before more
        // of its expression.
        static constexpr auto ends = std::array<std::string_view, 10>{
            "(", "=", "==", ";", "{", "}", ")", "pre", "post", "requires"};
        const auto declaration = open + 1 < token_count() &&
            token_at(open).kind == token_kind::identifier && token_at(open + 1).text == ":";
        if (open < token_count() && !declaration &&
            std::ranges::find(ends, token_at(open).text) == ends.end()) {
            add_diagnostic(invalid_contract_code, diagnostic_severity::error, token_at(*close).span,
                           "expected '(' after the contract group's '>' - parenthesize a "
                           "group or flag that holds '>', as '(x > 0)'");
            return false;
        }
    }
    const auto close = token_at(open).text == "(" ? bracket_close(*tokens_, open, token_count())
                                                  : std::optional<std::size_t>{};
    if (token_at(open).text == "(" && !close) {
        add_diagnostic(unmatched_open_parenthesis_code, diagnostic_severity::error,
                       token_at(open).span, "expected ')'");
        return false;
    }
    const auto items = close ? top_level_items(open + 1, *close)
                             : std::vector<std::pair<std::size_t, std::size_t>>{};
    if (items.empty() || items.size() > 2 || has_empty_item(open + 1, *close)) {
        add_diagnostic(invalid_contract_code, diagnostic_severity::error, keyword.span,
                       "expected '" + keyword.text + "(condition)' or '" + keyword.text +
                           "(condition, message)'");
        return false;
    }
    // A capture's name is none that the contract mentions, in an interpolation
    // included, nor a function expression's own capture in it.
    auto taken = std::set<std::string>{};
    for (auto position = index + 1; close && position < *close; ++position) {
        const auto& value = token_at(position);
        taken.insert(value.text);
        if (value.kind != token_kind::string_literal) continue;
        for (const auto& nested : interpolated_expressions(value.text)) {
            for (const auto& token : expression_tokens(nested)) taken.insert(token.text);
        }
    }
    // The text of [begin, end) with each `$` capture, also one in a string
    // interpolation, replaced by the name of a new capture, which `own` records
    // as replacing its source text; nullopt after an error.
    auto own = std::vector<source_replacement>{};
    const auto captured_text = [&](std::size_t begin,
                                   std::size_t end) -> std::optional<std::string> {
        own.clear();
        auto text = std::string{};
        auto piece = begin;
        // Where the source not yet in `text` begins.
        auto from = token_at(begin).span.begin;
        const auto source_to = [&](source_position to) { return source_at(from, to); };
        const auto add = [&](const std::string& expression, source_position at) {
            auto name = "_" + std::to_string(captures->size());
            for (auto number = captures->size(); taken.contains(name);) {
                name = "_" + std::to_string(++number);
            }
            taken.insert(name);
            captures->push_back({name, this->expression(expression, at)});
            return name;
        };
        for (auto position = begin; captures != nullptr && position < end; ++position) {
            const auto& value = token_at(position);
            if (value.kind == token_kind::string_literal) {
                if (const auto problems = interpolated_capture_problems(value,
                        "a '$' capture cannot contain another capture");
                    !problems.empty()) {
                    add_diagnostic(problems.front().code, problems.front().severity,
                                   problems.front().span, problems.front().message);
                    return std::nullopt;
                }
                auto literal = replace_interpolated_captures(value.text,
                    [&](const std::string& expression, bool, std::size_t at) {
                        return add(expression, literal_position(value, at));
                    });
                if (literal == value.text) continue;
                text += source_to(value.span.begin) + literal;
                own.push_back({value.span, literal});
                from = value.span.end;
                piece = position + 1;
                continue;
            }
            if (value.text != "$") continue;
            const auto captured = capture_begin(*tokens_, begin, position,
                                                experiments_ != nullptr ? *experiments_ : experiment_set{});
            if (!captured || *captured < piece) {
                // `(x$)$` captures an expression that holds the capture before it.
                if (captured) {
                    add_diagnostic(nested_capture_code, diagnostic_severity::error, value.span,
                                   "a '$' capture cannot contain another capture");
                    return std::nullopt;
                }
                if (follows_capture(*tokens_, position)) {
                    add_diagnostic(repeated_capture_code, diagnostic_severity::error, value.span,
                        "$ (capture) can appear at most once in a single postfix-expression");
                    return std::nullopt;
                }
                add_diagnostic(invalid_capture_code, diagnostic_severity::error, value.span,
                               invalid_capture_message(*tokens_, begin, position,
                                   "a '$' capture in a contract must follow an expression in a "
                                   "postcondition"));
                return std::nullopt;
            }
            text += source_to(token_at(*captured).span.begin);
            auto name = add(syntax_text(*captured, position), token_at(*captured).span.begin);
            // After `is` or `as`, a capture that begins with `(` is a value, and stays one.
            if (*captured > 0 && token_at(*captured).text == "(" &&
                (token_at(*captured - 1).text == "is" || token_at(*captured - 1).text == "as") &&
                !token_at(*captured - 1).escaped_identifier) {
                name = "(" + name + ")";
            }
            text += name;
            own.push_back({{token_at(*captured).span.begin, value.span.end}, name});
            if (diagnose_juxtaposition(captures->back().expression, *captured, position)) {
                return std::nullopt;
            }
            from = value.span.end;
            piece = position + 1;
        }
        return text + source_to(token_at(end - 1).span.end);
    };
    // A text with captures is rewritten: its tokens that are captures stand
    // for the source text they capture.
    const auto rewritten = [&](std::size_t begin,
                               std::size_t end) -> std::optional<parsed_expression> {
        const auto text = captured_text(begin, end);
        if (!text) return std::nullopt;
        auto result = expression(*text, token_at(begin).span.begin, own);
        diagnose_juxtaposition(result, begin, end, false, false, nullptr, !output.is_unevaluated());
        return result;
    };
    for (const auto& [begin, end] : group_items) {
        auto text = captured_text(begin, end);
        if (!text) return false;
        if (joined_close && &begin == &group_items.back().first) *text += ">";
        auto parsed = expression(*text, token_at(begin).span.begin, own);
        diagnose_juxtaposition(parsed, begin, end);
        if (begin == group_items.front().first) {
            // An escaped name is the name, as for a predefined group.
            const auto& first = token_at(begin);
            output.group = end == begin + 1 && first.escaped_identifier &&
                    !is_cpp1_reserved_name(first.text)
                ? expression(first.text, first.span.begin) : std::move(parsed);
        }
        else {
            output.flags.push_back(std::move(parsed));
        }
    }
    auto condition = rewritten(items.front().first, items.front().second);
    if (!condition) return false;
    output.condition = *std::move(condition);
    if (items.size() == 2) {
        auto message = rewritten(items[1].first, items[1].second);
        if (!message) return false;
        output.message = *std::move(message);
    }
    // An `unevaluated` contract is never evaluated, so once parsed it keeps
    // nothing for the analyses to read, use or move.
    if (output.is_unevaluated()) {
        output.flags.clear();
        output.condition = {};
        output.message = {};
        if (captures != nullptr) captures->clear();
    }
    index = *close + 1;
    return true;
}

auto token_cursor::using_declaration(std::size_t& index, std::string& target, bool& pack) const
    -> using_parse_result {
    if (index >= tokens_->size() || (*tokens_)[index].kind != token_kind::keyword ||
        (*tokens_)[index].text != "using") {
        return using_parse_result::not_using;
    }
    ++index;
    if (index >= tokens_->size()) return using_parse_result::invalid;
    if ((*tokens_)[index].text == "namespace") return using_parse_result::invalid;
    auto result = std::string{};
    if (index < tokens_->size() && (*tokens_)[index].text == "::") {
        result = "::";
        ++index;
    }
    auto append_component = [&]() -> bool {
        if (index >= tokens_->size()) return false;
        const auto& value = (*tokens_)[index];
        if (value.kind != token_kind::identifier && value.kind != token_kind::keyword && value.text != "_") {
            return false;
        }
        result += value.text;
        ++index;
        // A member of a class template specialization, `using B<T>::f;`.
        if (index < tokens_->size() && (*tokens_)[index].text == "<") {
            const auto close = angle_close(*tokens_, index, tokens_->size());
            if (!close) return false;
            result += syntax_text(index, *close + 1);
            index = *close + 1;
        }
        return true;
    };
    if (!append_component()) return using_parse_result::invalid;
    while (index < tokens_->size() && (*tokens_)[index].text == "::") {
        result += "::";
        ++index;
        if (!append_component()) return using_parse_result::invalid;
    }
    // A using-declaration or using-directive names a qualified name, whose
    // wildcard `_` is only its last component, after a namespace's name.
    const auto wildcard = [&](std::string_view component) {
        return result.starts_with(component) || result.find("::" + std::string{component}) !=
            std::string::npos;
    };
    // A pack expansion `using Ts::f...;` declares the member of each base.
    pack = index < tokens_->size() && (*tokens_)[index].text == "..." && !result.ends_with(wildcard_suffix);
    if (pack) ++index;
    if (result.find("::") == std::string::npos || index >= tokens_->size() ||
        (*tokens_)[index].text != ";" || wildcard("_::") || result == wildcard_suffix) {
        return using_parse_result::invalid;
    }
    ++index;
    target = std::move(result);
    return using_parse_result::valid;
}

auto token_cursor::diagnose_invalid_using(std::size_t index) -> void {
    const auto next = std::min(index + 1, tokens_->size() - 1);
    const auto& value = (*tokens_)[next];
    if (value.text == "namespace") {
        add_diagnostic(invalid_using_declaration_code, diagnostic_severity::error,
                       (*tokens_)[index].span,
                       "in Cpp2, write 'using the_namespace_name::_' to bring all names in the "
                       "namespace into scope using the '_' wildcard");
    }
    else if (value.kind == token_kind::identifier && next + 1 < tokens_->size() &&
             (*tokens_)[next + 1].text == "=") {
        add_diagnostic(invalid_using_declaration_code, diagnostic_severity::error,
                       (*tokens_)[index].span,
                       "'using " + value.text + " = ...' is Cpp1; a Cpp2 type alias is "
                       "written '" + value.text + ": type == ...;'");
    }
    else if (value.kind != token_kind::identifier && value.kind != token_kind::keyword &&
             value.text != "::" && value.text != "_") {
        add_diagnostic(invalid_using_declaration_code, diagnostic_severity::error, value.span,
                       "expected valid id-expression after 'using'");
    }
    else {
        add_diagnostic(invalid_using_declaration_code, diagnostic_severity::error,
                       (*tokens_)[index].span,
                       "expected a qualified name or a namespace '::_' wildcard after 'using'");
    }
}

auto token_cursor::diagnose_pack_using(std::size_t index) -> void {
    add_diagnostic(invalid_using_declaration_code, diagnostic_severity::error, (*tokens_)[index].span,
                   "a pack using-declaration 'using Ts::f...;' declares a member of each base, "
                   "so it is valid only in a type");
}

auto token_cursor::diagnose_incomplete_function_expression(std::size_t begin, std::size_t end)
    -> bool {
    end = std::min(end, tokens_->size());
    for (auto position = begin; position < end; ++position) {
        const auto& current = (*tokens_)[position];
        if (current.text != ":") continue;
        if (position + 1 >= end) continue;
        const auto& next = (*tokens_)[position + 1];
        if (position > begin) {
            const auto& previous = (*tokens_)[position - 1];
            if (previous.text != "(" && previous.text != "[" && previous.text != "{" &&
                previous.text != "," && previous.text != "=" && previous.text != "?" &&
                previous.text != "return" && previous.text != ":=") {
                continue;
            }
        }
        if (next.text != "(" && next.text != "<" && next.text != ":") continue;
        auto parameters = position + 1;
        if (next.text == "<") {
            const auto close = angle_close(*tokens_, parameters, end);
            if (!close) {
                add_diagnostic(unterminated_template_parameters_code, diagnostic_severity::error,
                               next.span, "expected '>' to close template parameter list");
                return true;
            }
            parameters = *close + 1;
            if (parameters < end && detail::angle_closes(token_at(parameters).text) != 0) {
                add_diagnostic(invalid_template_parameter_code, diagnostic_severity::error,
                               token_at(parameters).span,
                               std::string{stray_template_close_message});
                return true;
            }
        }
        if (parameters < end && token_at(parameters).text == "(" &&
            !bracket_close(*tokens_, parameters, end)) {
            add_diagnostic(unmatched_open_parenthesis_code, diagnostic_severity::error,
                           token_at(parameters).span, "expected ')'");
            return true;
        }
        add_diagnostic("function-expression-body", diagnostic_severity::error, current.span,
                       "a function expression needs a body - write ':(parameters) = body'");
        return true;
    }
    return false;
}

auto token_cursor::add_diagnostic(std::string_view code,
                                  diagnostic_severity severity,
                                  source_span span,
                                  std::string_view message) -> void {
    diagnostics_->push_back({std::string{code}, severity, span, std::string{message}});
}

trace::trace(std::string_view name, trace_sink sink)
    : enabled_{sink.kind == trace_sink_kind::stderr_stream} {
    if (enabled_) std::cerr << "parse " << name << '\n';
}

auto trace::enabled() const noexcept -> bool {
    return enabled_;
}

auto trace::event(std::string_view message) const -> void {
    if (!enabled_) return;
    std::cerr << message << '\n';
}

}
