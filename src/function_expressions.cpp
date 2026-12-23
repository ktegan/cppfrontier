#include <cppfrontier/pipeline.hpp>

#include "cpp1_expression_renderer.hpp"
#include "cpp1_text.hpp"
#include "parser_context.hpp"

#include <algorithm>
#include <cctype>
#include <functional>
#include <limits>
#include <map>
#include <numeric>
#include <optional>
#include <set>
#include <unordered_map>
#include <vector>

namespace cppfrontier {

namespace {

using detail::is_close_bracket;

// Whether the `}` at `close` ends a braced initializer such as `T{...}` rather
// than a block. A `{` in a statement begun by a control keyword, as in
// `if c {` or `do {`, opens a block.
template<class Tokens>
auto is_braced_initializer_close(const Tokens& tokens, std::size_t close) -> bool {
    const auto open = detail::bracket_open(tokens, 0, close);
    if (!open || *open == 0) return false;
    const auto& previous = tokens[*open - 1];
    if (previous.kind != token_kind::identifier && previous.text != ">" &&
        previous.text != "(" && previous.text != "," && previous.text != "[") {
        return false;
    }
    for (auto at = *open; at-- > 0;) {
        const auto& text = tokens[at].text;
        if (is_close_bracket(text)) {
            const auto inner = detail::bracket_open(tokens, 0, at);
            if (!inner) return true;
            at = *inner;
        }
        else if (text == ";" || text == "{" || text == "}" || text == "(" || text == "[") {
            return true;
        }
        else if (text == "if" || text == "while" || text == "for" || text == "do" ||
                 text == "else" || text == "try" || text == "inspect") {
            return false;
        }
    }
    return true;
}

// Whether the token at `position` is directly inside an inspect's
// alternatives, `inspect x -> T { ... }`, so a `;` there ends an alternative.
template<class Tokens>
auto in_inspect_alternatives(const Tokens& tokens, std::size_t position) -> bool {
    auto at = position;
    while (at-- > 0 && !detail::is_open_bracket(tokens[at].text)) {
        if (!is_close_bracket(tokens[at].text)) continue;
        const auto open = detail::bracket_open(tokens, 0, at);
        if (!open) return false;
        at = *open;
    }
    if (at >= position || tokens[at].text != "{") return false;
    while (at-- > 0) {
        const auto& text = tokens[at].text;
        if (is_close_bracket(text)) {
            const auto open = detail::bracket_open(tokens, 0, at);
            if (!open) return false;
            at = *open;
        }
        else if (text == "inspect") return true;
        else if (text == ";" || text == "{" || text == "}" || text == "=") return false;
    }
    return false;
}

// Whether the `(` at `open` begins an argument list: its contents read as an
// expression list, not as statement parameters such as `(copy i := 0)` or the
// names of a destructuring `(a, b) := value;`.
template<class Tokens>
auto is_argument_list(const Tokens& tokens, std::size_t open, std::size_t end) -> bool {
    const auto close = parser_detail::find_top_level(tokens, open + 1, end,
        parser_detail::angle_rule::expression, [&](std::size_t at) {
            return tokens[at].text == ":=" ||
                (tokens[at].text == ":" && tokens[at - 1].kind == token_kind::identifier);
        });
    return close < end && tokens[close].text == ")" &&
        (close + 1 == end || tokens[close + 1].text != ":=");
}

auto is_passing_word(std::string_view text) -> bool {
    return text == "in" || text == "copy" || text == "inout" || text == "out" ||
        text == "move" || text == "forward" || text == "in_ref" || text == "forward_ref";
}

// A `:` begins an unnamed function where an expression can begin: after an
// operator other than a member access `.` or `..`, a bracket other than `)` or
// `]`, a keyword that an expression follows (`return`, `for`, `if`, `while`,
// `throw`, `is`, `inspect`, `requires`, `if constexpr`, a loop's `next` or a
// comprehension's `yield`), or the `)` of a `for` statement's `do (e)` or of
// statement parameters. After a name, escaped ones included, it declares that
// name, also `is`, `inspect`, `next` or `yield` where a declaration or
// parameter begins, also after a name and `...`, and after a declaration's
// `:` it is an error.
template<class Tokens>
auto begins_function_expression(const Tokens& tokens, std::size_t position) -> bool {
    if (position == 0 || position + 1 >= tokens.size() || tokens[position].text != ":") {
        return false;
    }
    const auto& next = tokens[position + 1].text;
    if (next != "(" && next != "<") return false;
    const auto& previous = tokens[position - 1];
    if (previous.escaped_identifier) return false;
    if (previous.text == "return" || previous.text == "for" || previous.text == "if" ||
        previous.text == "while" || previous.text == "throw" || previous.text == "requires" ||
        (previous.text == "constexpr" && position >= 2 && tokens[position - 2].text == "if" &&
         !tokens[position - 2].escaped_identifier)) {
        return true;
    }
    // A loop's `next` clause and a comprehension's `yield` value are
    // expressions, but `next: (...)` that begins a declaration or a parameter
    // declares `next`. A `do` body's `}` is followed by its next clause.
    if (previous.text == "is" || previous.text == "inspect" || previous.text == "next" ||
        previous.text == "yield") {
        if (position < 2) return false;
        const auto& before = tokens[position - 2].text;
        if (before == "}") {
            const auto open = detail::bracket_open(tokens, 0, position - 2);
            return previous.text == "next" && open && *open > 0 &&
                tokens[*open - 1].text == "do";
        }
        return before != ";" && before != "{" && before != "(" &&
            before != "," && before != "public" && before != "protected" &&
            before != "private" && !is_passing_word(before);
    }
    // A `for` body after `do (e)`, and the statement after statement
    // parameters, may be a statement without braces.
    if (previous.text == ")") {
        const auto open = detail::bracket_open(tokens, 0, position - 1);
        if (!open || *open == 0) return false;
        const auto& before = tokens[*open - 1].text;
        return before == "do" || before == ";" || before == "{" || before == "}";
    }
    // The lexer reads `*` and `*=` as `pointer_suffix`, and `p*` as one token. A `*`
    // multiplies after an operand; elsewhere it begins a pointer type, as in `p: * :(...)`.
    if (previous.kind == token_kind::pointer_dereference || previous.text == "*=") return true;
    if (previous.text == "*") {
        if (position < 2) return false;
        const auto& left = tokens[position - 2];
        return left.kind == token_kind::identifier || left.kind == token_kind::integer_literal ||
            left.kind == token_kind::string_literal ||
            left.kind == token_kind::character_literal ||
            left.kind == token_kind::pointer_dereference || left.text == ")" || left.text == "]";
    }
    // `xs...: (` declares a pack, as a parameter does.
    if (previous.text == "..." && position >= 2 &&
        tokens[position - 2].kind == token_kind::identifier) {
        return false;
    }
    // A declaration's `:` is followed by a type.
    return previous.kind == token_kind::punctuation && previous.text != ")" &&
        previous.text != "]" && previous.text != "." && previous.text != ".." &&
        previous.text != ":" &&
        !previous.text.starts_with("operator");
}

struct extent final {
    std::size_t end;
    bool expression_body;
};

// The end of the function expression beginning at `begin`, or nullopt when the
// signature is not followed by an `=` body, as in the type `std::function<:(int) -> int>`.
template<class Tokens>
auto function_expression_extent(const Tokens& tokens, std::size_t begin)
    -> std::optional<extent> {
    const auto end = tokens.size();
    auto position = begin + 1;
    if (tokens[position].text == "<") {
        const auto close = detail::angle_close(tokens, position, end);
        if (!close) return std::nullopt;
        position = *close + 1;
    }
    if (position >= end || tokens[position].text != "(") return std::nullopt;
    const auto parameters_close = detail::bracket_close(tokens, position, end);
    if (!parameters_close) return std::nullopt;
    position = *parameters_close + 1;
    if (position >= end) return std::nullopt;
    // `:(x) x + 1` has no `=`, which the declaration parser reports.
    if (const auto& next = tokens[position].text; next != "->" && next != "=" && next != "==" &&
        next != "requires" && !detail::is_exception_specifier(next) && next != "pre" && next != "post") {
        if (is_close_bracket(next) || next == ";" || next == "," || next == ">" || next == ">>") {
            return std::nullopt;
        }
    }
    else {
        // The return type, `requires` clause and contracts end at the `=` or `==`
        // before the body.
        position = parser_detail::find_top_level(tokens, position, end,
            parser_detail::angle_rule::type, [&](std::size_t at) {
                const auto& text = tokens[at].text;
                return text == "=" || text == "==" || text == ";" || text == ",";
            });
        if (position >= end || (tokens[position].text != "=" && tokens[position].text != "==")) {
            return std::nullopt;
        }
        ++position;
    }
    if (position >= end) return std::nullopt;
    if (tokens[position].text == "{") {
        const auto close = detail::bracket_close(tokens, position, end);
        if (!close) return std::nullopt;
        return extent{*close + 1, false};
    }
    // A body with a bracket left open ends at the `;` after it.
    auto unclosed = std::optional<std::size_t>{};
    position = parser_detail::find_top_level(tokens, position, end,
        parser_detail::angle_rule::expression,
        [&](std::size_t at) { return tokens[at].text == "," || tokens[at].text == ";"; },
        [&](std::size_t open) { if (!unclosed) unclosed = open; });
    if (unclosed) return extent{parser_detail::unclosed_end(tokens, *unclosed, position), true};
    if (position < end && tokens[position].text == ";") {
        // The `;` ends the body inside a larger expression, as in
        // `f(:() = 0;)`, `T{:() = 0;}`, the expansion `(:() = xs$;...)` and the
        // invocation `:() = x;(a)`;
        // otherwise it ends the enclosing statement or inspect alternative.
        // An `is` or `as` that a `:` follows begins a declaration of that name.
        const auto following = position + 1 < end && !tokens[position + 1].escaped_identifier
            ? tokens[position + 1].text : "";
        const auto declares = position + 2 < end &&
            (tokens[position + 2].text == ":" || tokens[position + 2].text == ":=");
        if ((following == "(" && is_argument_list(tokens, position + 1, end)) ||
            following == ")" || following == "]" ||
            following == "," || following == "." || following == "..." ||
            (following == "is" && !declares && !in_inspect_alternatives(tokens, begin)) ||
            (following == "as" && !declares) || following == ">" || following == ">>" ||
            (following == "}" && is_braced_initializer_close(tokens, position + 1))) {
            ++position;
        }
    }
    return extent{position, true};
}

auto is_word(char character) -> bool {
    return std::isalnum(static_cast<unsigned char>(character)) || character == '_';
}

auto joined_text(const token_list& tokens, std::size_t begin, std::size_t end) -> std::string {
    auto result = std::string{};
    for (auto position = begin; position < end; ++position) {
        const auto text = parser_detail::written_text(tokens[position]);
        if (!result.empty() && !text.empty() && is_word(result.back()) && is_word(text.front())) {
            result += ' ';
        }
        result += text;
    }
    return result;
}

// The text of tokens [begin, end) with each token at its source position
// relative to the first, so that a position in the text maps to the source.
auto spaced_text(const token_list& tokens, std::size_t begin, std::size_t end) -> std::string {
    auto result = std::string{};
    auto at = begin < end ? tokens[begin].span.begin : source_position{};
    for (auto position = begin; position < end; ++position) {
        const auto& value = tokens[position];
        for (; at.line < value.span.begin.line; ++at.line) {
            result += '\n';
            at.column = 1;
        }
        if (at.column < value.span.begin.column) {
            result.append(value.span.begin.column - at.column, ' ');
            at.column = value.span.begin.column;
        }
        else if (!result.empty() && !value.text.empty() && is_word(result.back()) &&
                 is_word(value.text.front())) {
            result += ' ';
            ++at.column;
        }
        for (const auto character : parser_detail::written_text(value)) {
            result += character;
            if (character == '\n') {
                ++at.line;
                at.column = 1;
            }
            else {
                ++at.column;
            }
        }
    }
    return result;
}

// Whether the word at `at` before a `(` calls it: not `is`, `as` or
// `inspect`, nor, with their experiments, a `defer` that begins a statement
// or a comprehension's `yield`, after an operand.
auto calls_word(const token_list& tokens, std::size_t at, const experiment_set& experiments) -> bool {
    const auto& word = tokens[at];
    if (word.escaped_identifier) return true;
    if (word.text == "is" || word.text == "as" || word.text == "inspect") return false;
    const auto* previous = at == 0 ? nullptr : &tokens[at - 1];
    if (word.text == "defer" && experiments.enabled("defer")) {
        return previous != nullptr && previous->text != ";" && previous->text != "{" &&
            previous->text != "}";
    }
    if (word.text == "yield" && experiments.enabled("comprehension") && previous != nullptr) {
        return previous->text != ")" && previous->text != "]" &&
            (previous->kind == token_kind::punctuation || previous->kind == token_kind::keyword);
    }
    return true;
}

// The first token of the postfix expression ending just before the `$` at `position`.
auto postfix_begin(const token_list& tokens, std::size_t begin, std::size_t position,
                   const experiment_set& experiments) -> std::optional<std::size_t> {
    // The `<` of the template argument list closed by the `>` at `close`, when
    // a name precedes it.
    const auto template_open = [&](std::size_t close) -> std::optional<std::size_t> {
        auto depth = 0;
        for (auto at = close + 1; at-- > begin;) {
            const auto& text = tokens[at].text;
            if (is_close_bracket(text)) {
                const auto open = detail::bracket_open(tokens, 0, at);
                if (!open || *open < begin) return std::nullopt;
                at = *open;
            }
            else if (detail::angle_closes(text) > 0) depth += static_cast<int>(text.size());
            else if (text == "<" && --depth == 0) {
                if (at == begin || tokens[at - 1].kind != token_kind::identifier) return std::nullopt;
                return at;
            }
            else if (text == ";" || text == "{" || text == "}") return std::nullopt;
        }
        return std::nullopt;
    };
    auto current = position;
    while (current > begin) {
        const auto& text = tokens[current - 1].text;
        if (text == "&" || text == "?" || text == "++" || text == "--" || text == "~" ||
            (!text.empty() && text.find_first_not_of('*') == std::string::npos)) {
            --current;
            continue;
        }
        if (detail::angle_closes(text) > 0) {
            const auto open = template_open(current - 1);
            if (!open) return std::nullopt;
            current = *open;
            continue;
        }
        if (is_close_bracket(text)) {
            const auto open = detail::bracket_open(tokens, 0, current - 1);
            if (!open || *open < begin) return std::nullopt;
            current = *open;
            if (current == begin) return current;
            const auto& callee = tokens[current - 1];
            // `x$[0]$` captures twice in one postfix expression.
            if (callee.text == "$") return std::nullopt;
            if (detail::angle_closes(callee.text) > 0 && template_open(current - 1)) continue;
            if (callee.text == "..." && current >= begin + 2 && tokens[current - 2].text == "sizeof") {
                return current - 2;
            }
            if (callee.text == "sizeof" || callee.text == "alignof" || callee.text == "noexcept") {
                return current - 1;
            }
            if ((callee.kind != token_kind::identifier && !is_close_bracket(callee.text)) ||
                (callee.kind == token_kind::identifier && !calls_word(tokens, current - 1, experiments))) {
                return current;
            }
            continue;
        }
        const auto& value = tokens[current - 1];
        // The lexer reads `p*` as one token. A contextual word, as `type`, may name an object.
        if (is_declaration_name(value) || value.kind == token_kind::pointer_dereference ||
            value.text == "this" || value.text == "that") {
            --current;
            if (current > begin && tokens[current - 1].text == "::") {
                --current;
                // A leading `::` names the global namespace, as in `::g$`.
                if (current == begin) return current;
                const auto& scope = tokens[current - 1];
                if (scope.kind != token_kind::identifier && detail::angle_closes(scope.text) == 0 &&
                    scope.text != ")") {
                    return current;
                }
                continue;
            }
            if (current > begin + 1 && tokens[current - 1].text == ".") {
                --current;
                // The lexer reads the member call `x..f()` as two `.`.
                if (current > begin + 1 && tokens[current - 1].text == ".") --current;
                continue;
            }
            return current;
        }
        return std::nullopt;
    }
    return std::nullopt;
}

// Whether the postfix expression before the `$` at `position` is the type-id
// after an `is` or `as`, which is a value only when parenthesized.
auto follows_type_operator(const token_list& tokens, std::size_t begin, std::size_t position,
                           const experiment_set& experiments = {}) -> bool {
    const auto found = postfix_begin(tokens, begin, position, experiments);
    if (!found || *found == begin) return false;
    const auto& before = tokens[*found - 1];
    return (before.text == "is" || before.text == "as") && !before.escaped_identifier &&
        tokens[*found].text != "(";
}

// The expression a `$` at `position` captures: the postfix expression before
// it, which is not a type-id.
auto capture_begin(const token_list& tokens, std::size_t begin, std::size_t position,
                   const experiment_set& experiments = {}) -> std::optional<std::size_t> {
    if (follows_type_operator(tokens, begin, position, experiments)) return std::nullopt;
    return postfix_begin(tokens, begin, position, experiments);
}

// Whether the tokens [begin, end) name one of `parameters`, not as a member name.
auto names_parameter(const token_list& tokens, std::size_t begin, std::size_t end,
                     const std::set<std::string>& parameters) -> bool {
    for (auto at = begin; at < end; ++at) {
        if (parameters.contains(tokens[at].text) &&
            (at == 0 || (tokens[at - 1].text != "." && tokens[at - 1].text != ".."))) {
            return true;
        }
    }
    return false;
}

// The postconditions' `$` captures, in their groups and flags too, and their
// string literals, in the function expression `body`. A capture whose expression names one of its
// `parameters` or named return values is taken on entry to each call, as in a named function.
struct entry_capture_set final {
    std::set<std::size_t> captures;
    std::set<std::size_t> literals;
    std::set<std::string> parameters;
    // The `)` that closes the parameter list, and the body's `=` or `==`.
    std::size_t parameters_close = 0;
    std::size_t signature_end = 0;
    // The [begin, end) between them that the body evaluates: the contracts
    // and a named return value's initializer.
    std::vector<std::pair<std::size_t, std::size_t>> in_body;
};

auto entry_captures(const token_list& body) -> entry_capture_set {
    auto result = entry_capture_set{};
    auto open = std::size_t{1};
    if (open < body.size() && body[open].text == "<") {
        const auto close = detail::angle_close(body, open, body.size());
        if (!close) return result;
        open = *close + 1;
    }
    if (open >= body.size() || body[open].text != "(") return result;
    const auto parameters_close = detail::bracket_close(body, open, body.size());
    if (!parameters_close) return result;
    result.parameters_close = *parameters_close;
    auto& names = result.parameters;
    for (auto [at, end] : parser_detail::top_level_items(body, open + 1, *parameters_close)) {
        if (at + 1 < end && is_passing_word(body[at].text)) ++at;
        if (is_declaration_name(body[at])) names.insert(body[at].text);
    }
    // The signature ends at the body's `=` or `==`, outside its brackets and
    // contracts.
    auto at = *parameters_close + 1;
    for (; at < body.size() && body[at].text != "=" && body[at].text != "=="; ++at) {
        if (body[at].text == "(" || body[at].text == "[") {
            const auto close = detail::bracket_close(body, at, body.size());
            if (!close) break;
            if (body[at].text == "(" && body[at - 1].text == "->") {
                for (auto [item, end] : parser_detail::top_level_items(body, at + 1, *close)) {
                    // A named return value is the function's own, as a parameter is.
                    if (is_declaration_name(body[item])) names.insert(body[item].text);
                    for (; item < end && body[item].text != "="; ++item) {
                        if (!detail::is_open_bracket(body[item].text)) continue;
                        const auto nested = detail::bracket_close(body, item, end);
                        if (!nested) break;
                        item = *nested;
                    }
                    if (item < end) result.in_body.emplace_back(item + 1, end);
                }
            }
            at = *close;
            continue;
        }
        if (body[at].text != "pre" && body[at].text != "post") continue;
        auto condition = at + 1;
        if (condition < body.size() && body[condition].text == "<") {
            const auto close = detail::angle_close(body, condition, body.size());
            if (!close) break;
            condition = *close + 1;
        }
        if (condition >= body.size() || body[condition].text != "(") continue;
        const auto close = detail::bracket_close(body, condition, body.size());
        if (!close) break;
        for (auto dollar = at + 1; body[at].text == "post" && dollar < *close; ++dollar) {
            if (body[dollar].kind == token_kind::string_literal) result.literals.insert(dollar);
            if (body[dollar].text != "$") continue;
            const auto captured = capture_begin(body, at + 1, dollar);
            if (captured && names_parameter(body, *captured, dollar, names)) {
                result.captures.insert(dollar);
            }
        }
        result.in_body.emplace_back(at, *close + 1);
        at = *close;
    }
    // Without a body, as in `:() x$`, the declaration parser reports the
    // missing `=`.
    result.signature_end =
        at < body.size() && (body[at].text == "=" || body[at].text == "==") ? at
                                                                             : *parameters_close;
    return result;
}

// Whether the tokens [begin, end) of `body` are in a pack expansion there: in
// an item of an enclosing bracket or block, delimited by `,` or `;`, that holds
// a `...` outside nested brackets, as in `f(x...)`, `(... + x)` and
// `sizeof...(x)`, or in a comma fold, a bracket with a `...` item, as
// `(f(x), ...)`. Each round reads one enclosing bracket, whose other items
// are not in the item.
auto in_expansion(const token_list& body, std::size_t begin, std::size_t end) -> bool {
    const auto fold = [&](std::size_t at) {
        return body[at].text == "..." && at > 0 && at + 1 < body.size() &&
            (body[at - 1].text == "(" || body[at - 1].text == ",") &&
            (body[at + 1].text == ")" || body[at + 1].text == ",");
    };
    for (;;) {
        auto found = false;
        auto left = begin;
        auto in_item = true;
        for (auto depth = 0; left > 0; --left) {
            const auto& text = body[left - 1].text;
            if (is_close_bracket(text)) ++depth;
            else if (detail::is_open_bracket(text) && depth-- == 0) break;
            else if (depth == 0 && (text == "," || text == ";")) in_item = false;
            else if (depth == 0 && (in_item || fold(left - 1)) && text == "...") found = true;
        }
        auto right = end;
        in_item = true;
        for (auto depth = 0; right < body.size(); ++right) {
            const auto& text = body[right].text;
            if (detail::is_open_bracket(text)) ++depth;
            else if (is_close_bracket(text) && depth-- == 0) break;
            else if (depth == 0 && (text == "," || text == ";")) in_item = false;
            else if (depth == 0 && (in_item || fold(right)) && text == "...") found = true;
        }
        if (found) return true;
        if (left == 0 || right == body.size()) return false;
        begin = left - 1;
        end = right + 1;
    }
}

// `in_expansion` for a body rewritten from the back, in constant time: the
// tokens left of the one being rewritten, which are as `body` has them, and
// those `push`ed so far, the rewritten tokens right of it, nearest last.
// Each search of `in_expansion` reads tokens on each side in rounds, each up
// to an enclosing bracket and finding a `...` before a `,` or `;`, until a
// round finds one or one side reaches the end; each position keeps the round
// of its first `...` and of its end, for a search that begins there.
class expansion_finder final {
public:
    explicit expansion_finder(const token_list& body) {
        auto opens = std::vector<std::size_t>{};
        left_.reserve(body.size());
        for (auto at = std::size_t{0}; at < body.size(); ++at) {
            const auto& text = body[at].text;
            auto scan = segment{};
            if (is_close_bracket(text)) {
                // The tokens within the brackets are not in the item.
                if (!opens.empty()) {
                    scan = opens.back() > 0 ? left_[opens.back() - 1].scan : segment{};
                    opens.pop_back();
                }
            }
            else if (detail::is_open_bracket(text)) {
                opens.push_back(at);
                scan = {at, false};
            }
            else if (text == "," || text == ";") {
                // The other items of the bracket are not in the item, but a
                // `...` item makes it a comma fold.
                const auto fold = text == "," && at >= 2 &&
                    (left_[at - 1].scan.fold ||
                     (body[at - 1].text == "..." &&
                      (body[at - 2].text == "(" || body[at - 2].text == ",")));
                scan = {opens.empty() ? std::nullopt : std::optional{opens.back()}, false, fold};
            }
            else {
                if (at > 0) scan = left_[at - 1].scan;
                scan.found = scan.found || text == "...";
            }
            left_.push_back({scan, rounds(scan, scan.stop && *scan.stop > 0
                                                    ? &left_[*scan.stop - 1].rounds : nullptr)});
        }
    }

    // Adds the next rewritten token, which is left of those added before.
    auto push(const token& value) -> void {
        const auto& text = value.text;
        const auto at = right_.size();
        pushed_.push_back(text == "..." ? '.' : text == "," || text == ")" ? ',' : ' ');
        auto scan = segment{};
        if (detail::is_open_bracket(text)) {
            if (!closes_.empty()) {
                scan = closes_.back() > 0 ? right_[closes_.back() - 1].scan : segment{};
                closes_.pop_back();
            }
        }
        else if (is_close_bracket(text)) {
            closes_.push_back(at);
            scan = {at, false};
        }
        else if (text == "," || text == ";") {
            const auto fold = text == "," && at >= 2 &&
                (right_[at - 1].scan.fold ||
                 (pushed_[at - 1] == '.' && pushed_[at - 2] == ','));
            scan = {closes_.empty() ? std::nullopt : std::optional{closes_.back()}, false, fold};
        }
        else {
            if (at > 0) scan = right_[at - 1].scan;
            scan.found = scan.found || text == "...";
        }
        right_.push_back({scan, rounds(scan, scan.stop && *scan.stop > 0
                                                 ? &right_[*scan.stop - 1].rounds : nullptr)});
    }

    // `in_expansion(body, begin, end)`, where the tokens from `end` are those pushed.
    [[nodiscard]] auto in_expansion(std::size_t begin) const -> bool {
        const auto left = begin > 0 ? left_[begin - 1].rounds : progress{};
        const auto right = right_.empty() ? progress{} : right_.back().rounds;
        return std::min(left.found, right.found) <= std::min(left.end, right.end);
    }

private:
    static constexpr auto never = std::numeric_limits<std::size_t>::max();

    // One round's read from a token: the bracket that ends it, if any,
    // whether it finds a `...` in the item, and whether one is an item of the
    // bracket on that side, as in a comma fold.
    struct segment final {
        std::optional<std::size_t> stop;
        bool found = false;
        bool fold = false;
    };
    // The rounds of a search from a token: the first that finds a `...`, and
    // the one that reaches the end.
    struct progress final {
        std::size_t found = never;
        std::size_t end = 1;
    };
    struct position final {
        segment scan;
        progress rounds;
    };

    // The rounds of a search whose first round reads `scan` and whose next
    // begins with `next`, or at the end when that is null.
    static auto rounds(const segment& scan, const progress* next) -> progress {
        const auto found = scan.found || scan.fold;
        if (!scan.stop) return {found ? 1 : never, 1};
        const auto rest = next != nullptr ? *next : progress{};
        return {found ? 1 : rest.found == never ? never : rest.found + 1, rest.end + 1};
    }

    std::vector<position> left_;
    std::vector<position> right_;
    std::vector<std::size_t> closes_;
    // Each pushed token as '.' for `...`, ',' for `,` or `)`, and ' ' otherwise.
    std::vector<char> pushed_;
};

// Whether the postfix expression ending just before the `$` at `position`
// already holds a capture.
auto follows_capture(const token_list& tokens, std::size_t position) -> bool {
    for (auto current = position; current-- > 0;) {
        const auto& value = tokens[current];
        if (value.text == "$") return true;
        // `is` and `as` are binary operators.
        if ((value.text == "is" || value.text == "as") && !value.escaped_identifier) return false;
        if (is_close_bracket(value.text)) {
            const auto open = detail::bracket_open(tokens, 0, current);
            if (!open) return false;
            current = *open;
        }
        else if (value.kind != token_kind::identifier &&
                 value.kind != token_kind::pointer_dereference && value.text != "." &&
                 value.text != ".." && value.text != "::" && value.text != "&" &&
                 value.text != "this" && value.text != "that") {
            return false;
        }
    }
    return false;
}

}

auto parser_detail::capture_begin(const token_list& tokens, std::size_t begin,
                                  std::size_t position, const experiment_set& experiments)
    -> std::optional<std::size_t> {
    return cppfrontier::capture_begin(tokens, begin, position, experiments);
}

auto parser_detail::invalid_capture_message(const token_list& tokens, std::size_t begin,
                                            std::size_t position, std::string_view otherwise)
    -> std::string {
    if (!follows_type_operator(tokens, begin, position)) return std::string{otherwise};
    return tokens[*postfix_begin(tokens, begin, position, {}) - 1].text == "as"
        ? "a '$' capture cannot follow the type-id after 'as'"
        : "a '$' capture cannot follow the type-id after 'is' - a value there is "
          "parenthesized, as in 'x is (v$)'";
}

auto parser_detail::follows_capture(const token_list& tokens, std::size_t position) -> bool {
    return cppfrontier::follows_capture(tokens, position);
}

// A capture is the postfix expression before its `$`, as outside a string, in
// the expression that the interpolation spells.
auto parser_detail::replace_interpolated_captures(
    std::string text,
    const std::function<std::string(const std::string&, bool, std::size_t)>& capture)
    -> std::string {
    const auto raw = text.starts_with("$R");
    const auto parts = detail::scan_interpolations(text).parts;
    // From the back, so that a replacement keeps the earlier offsets.
    for (auto part = parts.rbegin(); part != parts.rend(); ++part) {
        const auto [open, close] = *part;
        auto expression = std::string{};
        // Where each character's spelling begins, and whether it is outside literals.
        auto origin = std::vector<std::size_t>{};
        auto in_code = std::vector<bool>{};
        detail::read_interpolation(text, open + 1, close, raw,
            [&](char value, std::size_t at, bool code) {
                expression += value;
                origin.push_back(at);
                in_code.push_back(code);
                return false;
            });
        origin.push_back(close);
        // The format specification is not code.
        const auto code = detail::split_interpolation(expression).first.size();
        const auto whole = source_text{expression.substr(0, code)};
        const auto all = tokenize(whole, 1, static_cast<std::uint32_t>(whole.line_starts().size() + 1));
        // The replacements of [begin, end) of `expression`, from the back.
        struct edit final {
            std::size_t begin;
            std::size_t end;
            std::string text;
        };
        auto edits = std::vector<edit>{};
        const auto offset_of = [&](const token& value) {
            return whole.line_starts()[value.span.begin.line - 1] + value.span.begin.column - 1;
        };
        for (auto dollar = code; dollar-- > 0;) {
            if (expression[dollar] != '$' || !in_code[dollar]) continue;
            const auto before = source_text{expression.substr(0, dollar)};
            const auto tokens = tokenize(before, 1,
                static_cast<std::uint32_t>(before.line_starts().size() + 1));
            const auto captured = capture_begin(tokens, 0, tokens.size());
            if (!captured) {
                // A `$` that captures nothing is dropped, after its error.
                if (std::ranges::any_of(all, [&](const token& value) {
                        return value.text == "$" && offset_of(value) == dollar;
                    })) {
                    edits.push_back({dollar, dollar + 1, ""});
                }
                continue;
            }
            const auto position = tokens[*captured].span.begin;
            const auto begin = before.line_starts()[position.line - 1] + position.column - 1;
            const auto captured_text = expression.substr(begin, dollar - begin);
            // Whether the interpolation expands the capture, as in `(xs$ + ...)`.
            const auto first = std::ranges::find_if(all, [&](const token& value) {
                return offset_of(value) == begin;
            });
            const auto last = std::ranges::find_if(all, [&](const token& value) {
                return offset_of(value) == dollar;
            });
            const auto expanded = first != all.end() && last != all.end() &&
                in_expansion(all, static_cast<std::size_t>(first - all.begin()),
                             static_cast<std::size_t>(last - all.begin()) + 1);
            const auto replacement = capture(captured_text, expanded, origin[begin]);
            if (replacement != captured_text + "$") edits.push_back({begin, dollar + 1, replacement});
            dollar = begin;
        }
        // The captures in the interpolations of a string literal in this one.
        for (auto literal = all.rbegin(); literal != all.rend(); ++literal) {
            if (literal->kind != token_kind::string_literal) continue;
            const auto offset = [&](source_position at) {
                return whole.line_starts()[at.line - 1] + at.column - 1;
            };
            const auto begin = offset(literal->span.begin);
            const auto end = offset(literal->span.end);
            const auto covered = std::ranges::any_of(edits, [&](const edit& captured) {
                return captured.begin <= begin && end <= captured.end;
            });
            if (covered) continue;
            auto replaced = replace_interpolated_captures(literal->text,
                [&](const std::string& captured, bool expanded, std::size_t at) {
                    return capture(captured, expanded, origin[begin + at]);
                });
            if (replaced == literal->text) continue;
            if (!raw) {
                auto spelled = std::string{};
                for (const auto value : replaced) {
                    if (value == '"' || value == '\\') spelled += '\\';
                    spelled += value;
                }
                replaced = std::move(spelled);
            }
            edits.push_back({begin, end, std::move(replaced)});
        }
        std::ranges::sort(edits, std::greater<>{}, &edit::begin);
        for (const auto& [begin, end, replacement] : edits) {
            text.replace(origin[begin], origin[end] - origin[begin], replacement);
        }
    }
    return text;
}

namespace {

auto extract(token_list& tokens, token_list& declarations, function_expression_result& result,
             std::size_t first_index, const experiment_set& experiments) -> void;

// `text` as an ordinary string's interpolation spells it `levels` deep, with
// each `"` and `\` escaped at each level.
auto spelled(std::string text, int levels) -> std::string {
    for (; levels > 0; --levels) {
        auto result = std::string{};
        for (const auto value : text) {
            if (value == '"' || value == '\\') result += '\\';
            result += value;
        }
        text = std::move(result);
    }
    return text;
}

// How many ordinary strings' interpolations a string literal token is in,
// as its source spelling is wider than its text, or 0.
auto escape_levels(const token& value) -> int {
    if (value.kind != token_kind::string_literal || value.span.begin.line != value.span.end.line ||
        value.span.end.column < value.span.begin.column) {
        return 0;
    }
    const auto width = value.span.end.column - value.span.begin.column;
    auto spelling = value.text;
    for (auto levels = 0; spelling.size() <= width; ++levels) {
        if (spelling.size() == width) return levels;
        auto next = spelled(spelling, 1);
        // Text without a quote or backslash is spelled alike at every level.
        if (next.size() == spelling.size()) return 0;
        spelling = std::move(next);
    }
    return 0;
}

// The source position of each offset in the text of `value`, and of its end.
auto positions_of(const token& value) -> std::vector<source_position> {
    const auto levels = escape_levels(value);
    auto result = std::vector<source_position>{};
    result.reserve(value.text.size() + 1);
    result.push_back(value.span.begin);
    for (const auto character : value.text) {
        auto next = result.back();
        // Each level escapes each `"` and `\`, and each escape.
        if (levels != 0) next.column += character == '"' || character == '\\' ? 1u << levels : 1u;
        else if (character != '\n') ++next.column;
        else next = {next.line + 1, 1};
        result.push_back(next);
    }
    return result;
}

auto offset_at(const token& value, source_position position) -> std::size_t {
    if (escape_levels(value) != 0) {
        const auto positions = positions_of(value);
        auto offset = std::size_t{0};
        while (offset < value.text.size() && positions[offset].column < position.column) ++offset;
        return offset;
    }
    auto offset = std::size_t{0};
    for (auto line = value.span.begin.line; line < position.line; ++line) {
        offset = value.text.find('\n', offset) + 1;
    }
    const auto line_begin = position.line == value.span.begin.line ? value.span.begin.column : 1;
    return offset + position.column - line_begin;
}

// The tokens of `text`, which begins at `begin` in the source.
auto tokenize_at(std::string_view text, source_position begin) -> token_list {
    const auto lines = static_cast<std::uint32_t>(std::count(text.begin(), text.end(), '\n'));
    auto tokens = tokenize(source_text{std::string{text}}, 1, lines + 2);
    for (auto& moved : tokens) {
        for (auto* at : {&moved.span.begin, &moved.span.end}) {
            if (at->line == 1) at->column += begin.column - 1;
            at->line += begin.line - 1;
        }
    }
    return tokens;
}

}

auto parser_detail::literal_position(const token& value, std::size_t offset)
    -> source_position {
    const auto positions = positions_of(value);
    const auto end = positions.back();
    if (end.line != value.span.end.line || end.column != value.span.end.column ||
        offset >= positions.size()) {
        return value.span.begin;
    }
    return positions[offset];
}

auto parser_detail::interpolation_tokens(const token& value, std::string_view written)
    -> std::vector<token_list> {
    auto result = std::vector<token_list>{};
    // An offset in the text of `value` is mapped to one in its spelling, and a
    // token between renamed parts is at the literal.
    const auto raw = value.text.starts_with("$R");
    const auto positions = positions_of(value);
    auto shown = value;
    if (!written.empty()) shown.text = written;
    const auto shown_positions = written.empty() ? std::vector<source_position>{}
                                                 : positions_of(shown);
    const auto mapping = detail::written_offsets{written.empty() ? value.text : written,
                                                 value.text};
    const auto at = [&](std::size_t offset) {
        if (written.empty()) return positions[offset];
        const auto mapped = mapping(offset);
        return mapped ? shown_positions[*mapped] : value.span.begin;
    };
    for (const auto& [open, close] : detail::scan_interpolations(value.text).parts) {
        auto expression = std::string{};
        auto origin = std::vector<std::size_t>{};
        detail::read_interpolation(value.text, open + 1, close, raw,
            [&](char character, std::size_t offset, bool) {
                expression += character;
                origin.push_back(offset);
                return false;
            });
        origin.push_back(close);
        expression.resize(detail::split_interpolation(expression).first.size());
        // The last token ends before the spaces that may follow it.
        while (!expression.empty() && std::isspace(static_cast<unsigned char>(expression.back())) != 0) {
            expression.pop_back();
        }
        origin.resize(expression.size() + 1);
        const auto begin = positions[open + 1];
        auto& tokens = result.emplace_back(tokenize_at(expression, begin));
        // Where each line of the expression begins in it.
        auto lines = std::vector<std::size_t>{0};
        for (auto offset = std::size_t{0}; offset < expression.size(); ++offset) {
            if (expression[offset] == '\n') lines.push_back(offset + 1);
        }
        const auto place = [&](source_position position) {
            const auto line = std::min<std::size_t>(position.line - begin.line, lines.size() - 1);
            const auto offset = lines[line] + position.column -
                (line == 0 ? begin.column : std::uint32_t{1});
            return at(origin[std::min(offset, origin.size() - 1)]);
        };
        for (auto& moved : tokens) {
            moved.span.begin = place(moved.span.begin);
            moved.span.end = place(moved.span.end);
        }
    }
    return result;
}

auto parser_detail::interpolated_capture(const token& value) -> std::optional<source_span> {
    for (const auto& part : interpolation_tokens(value)) {
        for (const auto& inner : part) {
            if (inner.text == "$") return inner.span;
            if (inner.kind != token_kind::string_literal) continue;
            if (const auto found = interpolated_capture(inner)) return found;
        }
    }
    return std::nullopt;
}

// The checks of a capture outside a string, in the expression an
// interpolation spells.
auto parser_detail::interpolated_capture_problems(const token& value,
                                                  std::string_view nested_message)
    -> std::vector<diagnostic> {
    auto result = std::vector<diagnostic>{};
    for (const auto& part : interpolation_tokens(value)) {
        for (auto dollar = std::size_t{0}; dollar < part.size(); ++dollar) {
            if (part[dollar].kind == token_kind::string_literal) {
                auto inner = interpolated_capture_problems(part[dollar], nested_message);
                result.insert(result.end(), inner.begin(), inner.end());
                continue;
            }
            if (part[dollar].text != "$") continue;
            const auto captured = capture_begin(part, 0, dollar);
            if (!captured) {
                if (follows_capture(part, dollar)) {
                    result.push_back({"repeated-capture", diagnostic_severity::error,
                        part[dollar].span,
                        "$ (capture) can appear at most once in a single postfix-expression"});
                }
                else {
                    result.push_back({"invalid-capture", diagnostic_severity::error,
                        part[dollar].span, invalid_capture_message(part, 0, dollar,
                            "a '$' capture must follow the expression it captures")});
                }
                continue;
            }
            for (auto inner = *captured; inner < dollar; ++inner) {
                const auto nested = part[inner].text == "$"
                    ? std::optional{part[inner].span}
                    : part[inner].kind == token_kind::string_literal
                        ? interpolated_capture(part[inner])
                        : std::nullopt;
                if (!nested) continue;
                result.push_back({"nested-capture", diagnostic_severity::error, *nested,
                                  std::string{nested_message}});
                break;
            }
        }
    }
    return result;
}

auto parser_detail::source_tokens(const parsed_expression& text) -> token_list {
    const auto begin = text.position_of(0);
    return begin ? tokenize_at(text.source(), *begin) : token_list{};
}

namespace {

// Extracts the function expressions in the interpolations of the string
// literal `value`, which then names them.
auto extract_interpolated(token& value, token_list& declarations,
                          function_expression_result& result, std::size_t first_index,
                          const experiment_set& experiments) -> void {
    auto text = value.text;
    const auto chunks = detail::scan_interpolations(value.text).parts;
    const auto positions = positions_of(value);
    for (auto chunk = chunks.rbegin(); chunk != chunks.rend(); ++chunk) {
        const auto [open, close] = *chunk;
        // An ordinary string's interpolation is tokenized as `unescape_interpolation`
        // reads it; `origin` maps each character to where its spelling begins.
        auto expression = std::string{};
        auto origin = std::vector<std::size_t>{};
        const auto raw = value.text.starts_with("$R");
        detail::read_interpolation(value.text, open, close + 1, raw,
            [&](char character, std::size_t offset, bool) {
                expression += character;
                origin.push_back(offset);
                return false;
            });
        origin.push_back(close + 1);
        if (expression.find(':') == std::string::npos) continue;
        const auto begin = positions[open];
        auto tokens = tokenize_at(expression, begin);
        // A token spans its escaped source text, which the parser reads as the token's.
        auto unescaped = std::vector<source_replacement>{};
        for (auto& moved : tokens) {
            if (raw) continue;
            // A token's span includes the escapes that spell it.
            const auto after = [&](std::size_t index) {
                return positions[origin[index]].column;
            };
            moved.span.begin.column = after(moved.span.begin.column - begin.column);
            moved.span.end.column = after(moved.span.end.column - begin.column);
            const auto from = offset_at(value, moved.span.begin);
            if (value.text.compare(from, offset_at(value, moved.span.end) - from, moved.text) != 0) {
                unescaped.push_back({moved.span, moved.text});
            }
        }
        const auto extracted = result.expressions.size();
        const auto replaced = result.replacements.size();
        extract(tokens, declarations, result, first_index, experiments);
        if (result.expressions.size() == extracted) continue;
        // A nested literal whose own interpolations were rewritten reads as its new text.
        const auto key = [](source_position at) { return std::pair{at.line, at.column}; };
        std::erase_if(unescaped, [&](const source_replacement& old) {
            return std::any_of(result.replacements.begin() + static_cast<std::ptrdiff_t>(replaced),
                               result.replacements.end(), [&](const source_replacement& rewritten) {
                return key(rewritten.span.begin) == key(old.span.begin) &&
                    key(rewritten.span.end) == key(old.span.end);
            });
        });
        result.replacements.insert(result.replacements.end(), unescaped.begin(), unescaped.end());
        // The names of the function expressions, also those in a string literal.
        for (auto name = tokens.rbegin(); name != tokens.rend(); ++name) {
            if (!is_function_expression_name(name->text) &&
                name->kind != token_kind::string_literal) {
                continue;
            }
            const auto from = offset_at(value, name->span.begin);
            const auto length = offset_at(value, name->span.end) - from;
            const auto spelling = raw ? name->text : spelled(name->text, 1);
            if (text.compare(from, length, spelling) != 0) text.replace(from, length, spelling);
        }
    }
    if (text == value.text) return;
    result.replacements.push_back({value.span, text});
    value.text = std::move(text);
}

// The tokens as `extract` rewrites them back to front, in place: `tokens`
// keeps the unread [0, split), and from `start` holds the rewritten rest, so
// replacing a function expression moves none of the tokens after it.
struct rewritten_tokens final {
    token_list& tokens;
    std::size_t split;
    std::size_t start;

    auto operator[](std::size_t index) const -> const token& {
        return index < split ? tokens[index] : tokens[start + index - split];
    }
    auto size() const -> std::size_t { return split + tokens.size() - start; }
};

auto extract(token_list& tokens, token_list& declarations, function_expression_result& result,
             std::size_t first_index, const experiment_set& experiments) -> void {
    // At file scope, a `:` after a `;` or `}` begins a declaration without
    // its name, not a function expression.
    auto file_scope = std::vector<bool>(tokens.size());
    for (auto position = std::size_t{0}, depth = std::size_t{0}; position < tokens.size();
         ++position) {
        file_scope[position] = depth == 0;
        if (tokens[position].text == "{") ++depth;
        else if (tokens[position].text == "}" && depth > 0) --depth;
    }
    auto rewritten = rewritten_tokens{tokens, tokens.size(), tokens.size()};
    // The last function expression contains no other, so extracting from the
    // back lowers nested expressions innermost first.
    for (auto position = tokens.size(); position-- > 0;) {
        if (--rewritten.start != position) {
            tokens[rewritten.start] = std::move(tokens[position]);
        }
        rewritten.split = position;
        if (tokens[rewritten.start].kind == token_kind::string_literal) {
            extract_interpolated(tokens[rewritten.start], declarations, result, first_index, experiments);
            continue;
        }
        if (!begins_function_expression(rewritten, position) ||
            (file_scope[position] && position > 0 &&
             (tokens[position - 1].text == ";" || tokens[position - 1].text == "}"))) {
            continue;
        }
        const auto found = function_expression_extent(rewritten, position);
        if (!found) continue;
        // `f := :() -> int = 1;` and `(g(x));` on the next line read as a call.
        if (found->end < rewritten.size() && rewritten[found->end - 1].text == ";" &&
            rewritten[found->end].text == "(" &&
            rewritten[found->end].span.begin.line > rewritten[found->end - 1].span.end.line) {
            result.diagnostics.push_back({"function-expression-call",
                diagnostic_severity::error, rewritten[found->end].span,
                "this '(' calls the function expression whose body ends with the ';' on the "
                "line before - end the statement with another ';', or put the call's '(' "
                "right after the ';' to call it"});
        }
        auto expression = function_expression{};
        expression.name = "__cpp2_function_expression_" +
            std::to_string(first_index + result.expressions.size());
        auto body = token_list{};
        body.reserve(found->end - position);
        for (auto at = position; at < found->end; ++at) body.push_back(rewritten[at]);
        // A capture's name is none that the body mentions, in an interpolation
        // or a nested function expression included, so it hides no name the
        // body uses.
        auto& mentioned = result.mentioned[expression.name];
        const auto mention = [&](const std::string& name) {
            mentioned.insert(name);
            if (const auto nested = result.mentioned.find(name);
                nested != result.mentioned.end() && &nested->second != &mentioned) {
                mentioned.insert(nested->second.begin(), nested->second.end());
            }
        };
        for (const auto& value : body) {
            mention(value.text);
            if (value.kind != token_kind::string_literal) continue;
            for (const auto& nested : interpolated_expressions(value.text)) {
                for (const auto& token : parse_expression_text(nested).tokens) mention(token.text);
            }
        }
        auto taken = mentioned;
        // Captures are read from the back, so a repeated capture is placed at
        // its first occurrence; one in a string interpolation has no place.
        // `sightings` orders the captures by their last sighting, which is
        // their first occurrence.
        // Captures are the same when their tokens are and both or neither are
        // expanded, `keys` holding each one's.
        auto sightings = std::vector<std::size_t>{};
        auto keys = std::map<std::pair<std::string, bool>, std::size_t>{};
        auto sighting = std::size_t{0};
        const auto capture_name = [&](const std::string& key, bool expanded,
                                      std::optional<source_position> begin = std::nullopt,
                                      const std::string* spelled = nullptr) {
            const auto& text = spelled != nullptr ? *spelled : key;
            const auto found = keys.find({key, expanded});
            if (found != keys.end()) {
                const auto existing = expression.captures.begin() +
                    static_cast<std::ptrdiff_t>(found->second);
                if (begin) existing->expression = parsed_expression{text, false, false, false, begin};
                sightings[static_cast<std::size_t>(existing - expression.captures.begin())] =
                    sighting++;
                return existing->name;
            }
            auto name = "_" + std::to_string(expression.captures.size());
            for (auto number = expression.captures.size(); taken.contains(name);) {
                name = "_" + std::to_string(++number);
            }
            taken.insert(name);
            expression.captures.push_back(
                {name, parsed_expression{text, false, false, false, begin}, expanded});
            keys.try_emplace({key, expanded}, expression.captures.size() - 1);
            sightings.push_back(sighting++);
            return name;
        };
        const auto on_entry = entry_captures(body);
        // A capture is a member of the lambda, which its signature cannot name
        // outside what the body evaluates.
        const auto check_outside_signature = [&](std::size_t at) {
            if (at >= on_entry.signature_end ||
                std::ranges::any_of(on_entry.in_body, [&](const auto& range) {
                    return range.first <= at && at < range.second;
                })) {
                return;
            }
            result.diagnostics.push_back({"capture-in-signature", diagnostic_severity::error,
                body[at].span, "a '$' capture cannot appear in its function expression's "
                "parameters, return type or 'requires' clause, which cannot read a capture"});
        };
        // The body is rewritten from the back into `rewritten_body`, nearest last.
        auto rewritten_body = token_list{};
        rewritten_body.reserve(body.size());
        auto expansions = expansion_finder{body};
        const auto keep = [&](const token& value) {
            expansions.push(value);
            rewritten_body.push_back(value);
        };
        for (auto dollar = body.size(); dollar-- > 0;) {
            if (on_entry.captures.contains(dollar)) {
                keep(body[dollar]);
                continue;
            }
            if (body[dollar].kind == token_kind::string_literal) {
                for (auto& problem : parser_detail::interpolated_capture_problems(body[dollar],
                         "a '$' capture cannot contain another capture - capture the value in a "
                         "local of the enclosing function first")) {
                    result.diagnostics.push_back(std::move(problem));
                }
                const auto in_postcondition = on_entry.literals.contains(dollar);
                auto text = parser_detail::replace_interpolated_captures(body[dollar].text,
                    [&](const std::string& captured, bool expanded, std::size_t at) {
                        if (in_postcondition) {
                            const auto source = source_text{captured};
                            const auto tokens = tokenize(source, 1,
                                static_cast<std::uint32_t>(source.line_starts().size() + 1));
                            if (names_parameter(tokens, 0, tokens.size(), on_entry.parameters)) {
                                return captured + "$";
                            }
                        }
                        return capture_name(captured,
                                            expanded || expansions.in_expansion(dollar),
                                            parser_detail::literal_position(body[dollar], at));
                    });
                if (text != body[dollar].text) {
                    check_outside_signature(dollar);
                    // The literal may already read as the names of its function expressions.
                    const auto span = body[dollar].span;
                    const auto existing = std::find_if(result.replacements.begin(),
                        result.replacements.end(), [&](const auto& replacement) {
                            return std::pair{replacement.span.begin.line,
                                             replacement.span.begin.column} ==
                                std::pair{span.begin.line, span.begin.column};
                        });
                    if (existing != result.replacements.end()) existing->text = text;
                    else result.replacements.push_back({span, text});
                    body[dollar].text = std::move(text);
                }
                keep(body[dollar]);
                continue;
            }
            if (body[dollar].text != "$") {
                keep(body[dollar]);
                continue;
            }
            const auto captured = capture_begin(body, 0, dollar, experiments);
            if (!captured) {
                if (follows_capture(body, dollar)) {
                    result.diagnostics.push_back({"repeated-capture", diagnostic_severity::error,
                        body[dollar].span,
                        "$ (capture) can appear at most once in a single postfix-expression"});
                }
                else {
                    result.diagnostics.push_back({"invalid-capture", diagnostic_severity::error,
                        body[dollar].span, parser_detail::invalid_capture_message(body, 0, dollar,
                            "a '$' capture must follow the expression it captures")});
                }
                continue;
            }
            // A capture is evaluated where its function expression is written,
            // so its expression cannot capture again, also in an interpolation.
            for (auto inner = *captured; inner < dollar; ++inner) {
                auto nested = body[inner].text == "$";
                if (body[inner].kind == token_kind::string_literal) {
                    static_cast<void>(parser_detail::replace_interpolated_captures(body[inner].text,
                        [&](const std::string& text, bool, std::size_t) {
                            nested = true;
                            return text;
                        }));
                }
                if (!nested) continue;
                result.diagnostics.push_back({"nested-capture", diagnostic_severity::error,
                    body[inner].span,
                    "a '$' capture cannot contain another capture - capture the value in a "
                    "local of the enclosing function first"});
                break;
            }
            check_outside_signature(*captured);
            const auto spelled = spaced_text(body, *captured, dollar);
            const auto name = capture_name(joined_text(body, *captured, dollar),
                                           expansions.in_expansion(*captured),
                                           body[*captured].span.begin, &spelled);
            auto replacement = body[*captured];
            replacement.kind = token_kind::identifier;
            replacement.text = name;
            replacement.span.end = body[dollar].span.end;
            // After `is` or `as`, a capture that begins with `(` is a value, and stays one.
            const auto value_operand = *captured > 0 && body[*captured].text == "(" &&
                (body[*captured - 1].text == "is" || body[*captured - 1].text == "as") &&
                !body[*captured - 1].escaped_identifier;
            result.replacements.push_back({replacement.span, value_operand ? "(" + name + ")" : name});
            if (value_operand) {
                auto close = body[dollar];
                close.kind = token_kind::punctuation;
                close.text = ")";
                keep(close);
            }
            keep(replacement);
            if (value_operand) keep(body[*captured]);
            dollar = *captured;
        }
        body.assign(std::make_move_iterator(rewritten_body.rbegin()),
                    std::make_move_iterator(rewritten_body.rend()));
        // A lambda's init-captures are evaluated in order.
        auto order = std::vector<std::size_t>(expression.captures.size());
        std::iota(order.begin(), order.end(), std::size_t{0});
        std::ranges::sort(order, std::greater<>{},
                          [&](std::size_t index) { return sightings[index]; });
        auto ordered = std::vector<function_expression::capture>{};
        for (const auto index : order) ordered.push_back(std::move(expression.captures[index]));
        expression.captures = std::move(ordered);
        auto placeholder = rewritten[position];
        placeholder.kind = token_kind::identifier;
        placeholder.text = expression.name;
        placeholder.span.end = rewritten[found->end - 1].span.end;
        result.replacements.push_back({placeholder.span, expression.name});
        declarations.push_back(placeholder);
        declarations.insert(declarations.end(), body.begin(), body.end());
        if (declarations.back().text != ";" && found->expression_body) {
            auto semicolon = declarations.back();
            semicolon.kind = token_kind::punctuation;
            semicolon.text = ";";
            semicolon.span.begin = semicolon.span.end;
            declarations.push_back(semicolon);
        }
        rewritten.start += found->end - position - 1;
        tokens[rewritten.start] = std::move(placeholder);
        result.expressions.push_back(std::move(expression));
    }
    tokens.erase(tokens.begin(), tokens.begin() + static_cast<std::ptrdiff_t>(rewritten.start));
}

}

auto extract_function_expressions(token_list tokens, std::size_t first_index,
                                  const experiment_set& experiments) -> function_expression_result {
    auto result = function_expression_result{};
    auto declarations = token_list{};
    extract(tokens, declarations, result, first_index, experiments);
    tokens.insert(tokens.end(), declarations.begin(), declarations.end());
    std::sort(result.replacements.begin(), result.replacements.end(),
              [](const auto& left, const auto& right) {
                  return std::pair{left.span.begin.line, left.span.begin.column} <
                      std::pair{right.span.begin.line, right.span.begin.column};
              });
    result.tokens = std::move(tokens);
    return result;
}

}
