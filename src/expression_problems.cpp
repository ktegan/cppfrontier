#include "expression_problems.hpp"

#include "cpp1_text.hpp"
#include "diagnostic_codes.hpp"
#include "expression_queries.hpp"
#include "interpolation.hpp"
#include "operators.hpp"
#include "parser_context.hpp"
#include "passing_words.hpp"

#include <algorithm>
#include <array>
#include <initializer_list>
#include <iterator>
#include <ranges>
#include <span>
#include <utility>
#include <vector>

namespace cppfrontier::parser_detail {

namespace {

constexpr auto comma_operator_code = "comma-operator";

// The binary operator that a Cpp1 alternative token spells, as `&&` for
// `and`, or empty.
auto alternative_operator(std::string_view word) -> std::string_view {
    using spelling = std::pair<std::string_view, std::string_view>;
    static constexpr auto spellings = std::array<spelling, 9>{{
        {"and", "&&"}, {"or", "||"}, {"xor", "^"}, {"bitand", "&"}, {"bitor", "|"},
        {"and_eq", "&="}, {"or_eq", "|="}, {"xor_eq", "^="}, {"not_eq", "!="}}};
    const auto found = std::ranges::find(spellings, word, &spelling::first);
    return found != spellings.end() ? found->second : std::string_view{};
}

// What a check of an expression finds: a problem, or that validation reports
// the inspect expression at fault, or nothing.
struct fault final {
    std::optional<expression_problem> problem;
    bool validated = false;

    fault() = default;
    fault(expression_problem value) : problem{std::move(value)} {}
    fault(std::optional<expression_problem> value) : problem{std::move(value)} {}
    explicit operator bool() const { return problem.has_value() || validated; }

    [[nodiscard]] static auto by_validation() -> fault {
        auto result = fault{};
        result.validated = true;
        return result;
    }
};

// The first node of `node` and the nodes in it, in order, for which `find` finds a token.
template <typename Find>
auto first_in(const expression& node, const Find& find) -> std::optional<std::size_t> {
    if (const auto found = find(node)) return found;
    for (const auto& child : node.children) {
        if (const auto found = first_in(child, find)) return found;
    }
    return std::nullopt;
}

class problem_finder final {
public:
    problem_finder(const expression_text& tree, const expression_context& context)
        : tree_{tree}, tokens_{tree.tokens}, context_{context}, unparsed_{find_unparsed_tokens(tree)} {}

    [[nodiscard]] auto find() -> fault {
        using check = auto (problem_finder::*)() const -> fault;
        static constexpr auto syntax = std::array<check, 16>{
            &problem_finder::open_requires, &problem_finder::bracket_operand,
            &problem_finder::comprehension_head, &problem_finder::statement_keyword,
            &problem_finder::leading_inspect, &problem_finder::block_after_expression,
            &problem_finder::throw_operand, &problem_finder::postfix_spacing,
            &problem_finder::pointer_arithmetic, &problem_finder::chained_range,
            &problem_finder::requirement, &problem_finder::expansion_value,
            &problem_finder::range_dots, &problem_finder::expansion_operand,
            &problem_finder::type_operand, &problem_finder::is_operand};
        for (const auto one : syntax) {
            if (auto found = (this->*one)()) return found;
        }
        operand_ = find_juxtaposed_operand(tree_);
        if (const auto brace = find_braced_list(tree_); brace && (!operand_ || *brace < *operand_)) {
            operand_ = brace;
            braced_ = true;
        }
        static constexpr auto operands = std::array<check, 9>{
            &problem_finder::argument_marker, &problem_finder::marked_expansion,
            &problem_finder::statement_parameter, &problem_finder::second_operand,
            &problem_finder::unparsed_token, &problem_finder::value_assignment,
            &problem_finder::comma_list, &problem_finder::interpolation, &problem_finder::specifier};
        for (const auto one : operands) {
            if (auto found = (this->*one)()) return found;
        }
        return {};
    }

private:
    const expression_text& tree_;
    const std::vector<expression_token>& tokens_;
    const expression_context& context_;
    // The tokens outside every parsed expression, in order.
    std::vector<std::size_t> unparsed_;
    // The first operand that follows another, or braced list, and which it is.
    std::optional<std::size_t> operand_;
    bool braced_ = false;

    // The text of token `at`, or empty outside the expression.
    [[nodiscard]] auto text(std::size_t at) const -> std::string_view {
        return at < tokens_.size() ? std::string_view{tokens_[at].text} : std::string_view{};
    }
    [[nodiscard]] auto is(std::size_t at, expression_token_kind kind) const -> bool {
        return at < tokens_.size() && tokens_[at].kind == kind;
    }
    [[nodiscard]] auto is_identifier(std::size_t at) const -> bool {
        return is(at, expression_token_kind::identifier);
    }
    [[nodiscard]] auto is_punctuation(std::size_t at) const -> bool {
        return is(at, expression_token_kind::punctuation);
    }
    // Whether token `at` is the keyword `word`, not `__identifier__word`.
    [[nodiscard]] auto is_keyword(std::size_t at, std::string_view word) const -> bool {
        return is_identifier(at) && tokens_[at].text == word && tokens_[at].spelling.empty();
    }
    [[nodiscard]] auto is_unparsed(std::size_t at) const -> bool {
        return std::ranges::binary_search(unparsed_, at);
    }
    [[nodiscard]] auto close_of(std::size_t open) const -> std::optional<std::size_t> {
        return detail::bracket_close(tokens_, open, tokens_.size());
    }

    // The text of tokens [begin, end) as the source spaces it, with one space
    // where the source has whitespace or comments.
    [[nodiscard]] auto written(std::size_t begin, std::size_t end) const -> std::string {
        auto result = std::string{};
        for (auto at = begin; at < end; ++at) {
            if (at != begin && !tokens_[at].leading.empty()) result += ' ';
            result += tokens_[at].text;
        }
        return result;
    }

    using message = std::function<std::string(const problem_words&)>;

    [[nodiscard]] auto problem(std::string_view code, std::size_t token, message text) const -> expression_problem {
        return {code, token, std::nullopt, tokens_[token].text, std::move(text)};
    }
    [[nodiscard]] auto problem(std::string_view code, std::size_t token, std::string_view text) const
        -> expression_problem {
        return problem(code, token, [text](const problem_words&) { return std::string{text}; });
    }

    // Problems that several checks find.

    [[nodiscard]] auto open_parenthesis(std::size_t at) const -> expression_problem {
        return problem(unmatched_open_parenthesis_code, at, "expected ')'");
    }

    [[nodiscard]] auto statement_as_value(std::size_t at) const -> expression_problem {
        return problem(statement_as_initializer_code, at, [](const problem_words& words) {
            return "'" + words.word + "' begins a statement, not an expression";
        });
    }

    // Whether a `.` before a number, `.5`, is at `at`, where no operand precedes it.
    [[nodiscard]] auto leading_dot_number(std::size_t at) const -> bool {
        return text(at) == "." && is(at + 1, expression_token_kind::number) &&
            (at == 0 || (is_punctuation(at - 1) && text(at - 1) != ")" && text(at - 1) != "]"));
    }

    [[nodiscard]] auto incomplete(std::size_t at) const -> expression_problem {
        constexpr auto code = std::string_view{incomplete_expression_code};
        if (leading_dot_number(at)) {
            return problem(code, at, [number = tokens_[at + 1].text](const problem_words&) {
                return "a number begins with a digit - write '0." + number + "'";
            });
        }
        return problem(code, at, [](const problem_words& words) -> std::string {
            if (words.word == "." || words.word == "..") return "'" + words.word + "' must be followed by a member name";
            if (words.word == "...") return "'...' needs an operand";
            return "'" + words.word + "' is not part of an expression - is an operand missing?";
        });
    }

    // Whether the `{` at `open` holds a `;`, as a block does.
    [[nodiscard]] auto is_block(std::size_t open) const -> bool {
        const auto end = close_of(open).value_or(tokens_.size());
        return detail::find_top_level(tokens_, open + 1, end,
                                      [](std::size_t) { return std::optional<std::size_t>{}; },
                                      [&](std::size_t at) { return tokens_[at].text == ";"; }) < end;
    }

    [[nodiscard]] auto braced(std::size_t at) const -> expression_problem {
        return problem("braced-list", at, is_block(at)
            ? "a block '{ ... }' cannot follow an expression - is an 'if' or 'while' missing before the "
              "expression, or a ';' after it?"
            : "a braced list '{...}' is not Cpp2; write '(...)' or a typed value ':T = (...)'");
    }

    [[nodiscard]] auto fold_operand(std::size_t at) const -> expression_problem {
        return problem("fold-operand", at,
                       "each operand of a fold is a prefix expression, possibly with 'is' or 'as' - "
                       "parenthesize a binary one, as '((xs > 0) && ...)'");
    }

    [[nodiscard]] auto fold_parentheses(std::size_t at) const -> expression_problem {
        return problem("fold-parentheses", at,
                       "a fold expression is written in parentheses, '(xs + ...)', which may be a call's own "
                       "when it is the only argument, 'f(xs + ...)'");
    }

    // `(copy x := v)` or `(x := v)`, whose first word is at `at` and whose name is `name`.
    [[nodiscard]] auto misplaced_parameter(std::size_t at, const std::string& name) const -> expression_problem {
        return problem(argument_passing_code, at, [name, named = text(at) == name](const problem_words& words) {
            const auto written = words.as_written(name);
            const auto declared = named ? words.word : words.word + " " + written;
            return "'" + declared + " := ...' is a statement parameter, which goes before the statement it "
                "belongs to, as '(" + declared + " := value) if " + written + " { ... }'";
        });
    }

    // A requires expression whose `(` or `{` is left open is the error at it.
    [[nodiscard]] auto open_requires() const -> fault {
        for (const auto index : unparsed_) {
            if (text(index) != "requires" || !is_identifier(index)) continue;
            auto at = index + 1;
            if (text(at) == "(") {
                const auto close = close_of(at);
                if (!close) return open_parenthesis(at);
                at = *close + 1;
            }
            if (text(at) == "{" && !close_of(at)) {
                return problem(unmatched_open_brace_code, at, [](const problem_words& words) {
                    return unclosed_brace_message(words.line);
                });
            }
        }
        return {};
    }

    // `[1, 2]` or `[](int x) { ... }`: a `[` where an operand begins.
    [[nodiscard]] auto bracket_operand() const -> fault {
        constexpr auto ends_operand = std::array<std::string_view, 8>{")", "]", ">", "...", "$", "*", "&", "~"};
        for (auto index = std::size_t{0}; index < tokens_.size(); ++index) {
            if (text(index) != "[") continue;
            if (index == 0 || (is_punctuation(index - 1) &&
                               std::ranges::find(ends_operand, text(index - 1)) == ends_operand.end() &&
                               !(text(index - 1) == "?" && tree_.grammar.try_operator))) {
                return problem("bracket-operand", index,
                               "'[' cannot begin an expression - a list is written '(1, 2)', and a function "
                               "expression ':(x) = x + 1;'");
            }
        }
        return {};
    }

    // The unparsed tokens before the first `{` of them.
    [[nodiscard]] auto before_brace() const -> std::span<const std::size_t> {
        const auto brace = std::ranges::find_if(unparsed_, [&](auto index) { return text(index) == "{"; });
        return {unparsed_.begin(), brace};
    }

    // With the `comprehension` experiment, a `for` that does not begin one is
    // missing its `yield`, or, when one follows, has a malformed head.
    [[nodiscard]] auto comprehension_head() const -> fault {
        if (!tree_.grammar.comprehension) return {};
        const auto stray = find_stray_for(tree_);
        const auto before = before_brace();
        if (!stray || (before.size() < unparsed_.size() && *stray >= unparsed_[before.size()])) return {};
        const auto rest = std::ranges::subrange(tokens_.begin() + static_cast<std::ptrdiff_t>(*stray), tokens_.end());
        const auto yield = std::ranges::find(rest, std::string_view{"yield"}, &expression_token::text);
        // `do (x: T)` names a typed parameter.
        auto typed = false;
        for (auto at = *stray; at < static_cast<std::size_t>(yield - tokens_.begin()); ++at) {
            typed = typed || (text(at) == "do" && text(at + 1) == "(" && text(at + 3) == ":");
        }
        return problem("comprehension-yield", *stray, [end = yield == tokens_.end() ? " - 'yield' is missing"
                                                           : typed ? ", with an untyped name" : ""](const problem_words&) {
            return std::string{"a for-comprehension is 'for range do (name) [if guard] yield value'"} + end;
        });
    }

    // A statement keyword outside every parsed expression is never an operand,
    // though one inside a `{ ... }` that does not parse follows from that.
    [[nodiscard]] auto statement_keyword() const -> fault {
        const auto before = before_brace();
        const auto keyword = std::ranges::find_if(before, [&](auto index) {
            const auto word = text(index);
            return is_identifier(index) && (word == "if" || word == "while" || word == "do" || word == "for");
        });
        if (keyword != before.end()) {
            // Without the `comprehension` experiment, a `for` with a `yield` after it names it.
            if (!tree_.grammar.comprehension && text(*keyword) == "for") {
                for (auto at = *keyword; at < tokens_.size(); ++at) {
                    if (text(at) != "yield" || !is_identifier(at)) continue;
                    return problem(experiment_form_code, *keyword, [](const problem_words&) {
                        return experiment_message("for ... yield", "an expression", "comprehension");
                    });
                }
            }
            return statement_as_value(*keyword);
        }
        // A `try` is a statement, though its block reads as a braced list.
        for (auto at = std::size_t{0}; at < tokens_.size(); ++at) {
            if (is_keyword(at, "try")) return statement_as_value(at);
        }
        // A `throw` after the first token is where an operand goes, as is one in
        // the alternative of an inspect that does not parse.
        for (const auto at : unparsed_) {
            if (at > 0 && is_keyword(at, "throw")) return statement_as_value(at);
        }
        // A leading `throw` begins a statement only where the expression is one.
        if (!context_.statement && is_keyword(0, "throw")) return statement_as_value(0);
        return {};
    }

    // An inspect expression that does not parse holds the problem, which its
    // patterns, not operands, may be in.
    [[nodiscard]] auto leading_inspect() const -> fault {
        if (unparsed_.empty() || text(unparsed_.front()) != "inspect") return {};
        return inspect(unparsed_.front());
    }

    // A block after an expression holds statements, which are not operands,
    // unless an operand juxtaposed before it ends the expression.
    [[nodiscard]] auto block_after_expression() const -> fault {
        if (unparsed_.empty() || text(unparsed_.front()) != "{" || !is_block(unparsed_.front())) return {};
        const auto juxtaposed = find_juxtaposed_operand(tree_);
        if (juxtaposed && *juxtaposed <= unparsed_.front()) return {};
        return braced(unparsed_.front());
    }

    // A leading `throw(value)` is the whole statement, so nothing applies to it.
    [[nodiscard]] auto throw_operand() const -> fault {
        if (text(0) != "throw" || text(1) != "(" || !is_identifier(0)) return {};
        const auto close = close_of(1);
        if (!close || *close + 1 >= tokens_.size() || text(*close + 1) == ";") return {};
        return problem("throw-operand", *close + 1,
                       "'throw(value)' ends its statement: write the whole thrown value in its parentheses");
    }

    // The fold to write for the one whose operator `(xs *...)` spaces as postfix, or empty.
    // `(xs * ...)` is `(... * xs)`; with an initial value, `(xs * ... * 2)`
    // and `(2 * ... * xs)` fold the pack alone, `(... * xs) * 2`. Of two
    // names, the pack is the one declared as a pack, else the left one.
    [[nodiscard]] auto fold_for(std::size_t postfix) const -> std::string {
        auto open = postfix;
        for (auto depth = 0; open > 0;) {
            const auto bracket = text(--open);
            if (bracket == ")" || bracket == "]" || bracket == "}") ++depth;
            else if ((bracket == "(" || bracket == "[" || bracket == "{") && depth-- == 0) break;
        }
        const auto close = text(open) == "(" ? close_of(open) : std::nullopt;
        if (!close) return {};
        const auto& op = tokens_[postfix].text;
        const auto left = written(open + 1, postfix);
        if (postfix + 2 >= *close || text(postfix + 2) != op) return "(... " + op + " " + left + ")";
        const auto right = written(postfix + 3, *close);
        const auto name = [&](std::size_t begin, std::size_t end) { return end == begin + 1 && is_identifier(begin); };
        const auto right_pack = name(postfix + 3, *close) &&
            (!name(open + 1, postfix) || (context_.is_pack(text(postfix + 3)) && !context_.is_pack(text(open + 1))));
        return right_pack ? left + " " + op + " (... " + op + " " + right + ")"
                          : "(... " + op + " " + left + ") " + op + " " + right;
    }

    [[nodiscard]] auto postfix_spacing() const -> fault {
        const auto postfix = find_misleading_postfix(tree_);
        if (!postfix) return {};
        const auto next = text(*postfix + 1);
        const auto fold = next == "..." ? fold_for(*postfix) : std::string{};
        return problem("misleading-postfix-spacing", *postfix, [next = std::string{next}, fold](const problem_words& words) {
            const auto& word = words.word;
            const auto times = word == "*";
            const auto advice = next == "+" || next == "-"
                ? "to " + std::string{times ? "multiply" : "take a bitwise and"} + ", parenthesize the right "
                  "operand, as 'a " + word + " (-b)'; otherwise remove the space before '" + word + "'"
                : next == "~"
                ? std::string{"'~' is postfix in Cpp2, so to "} + (times ? "multiply by" : "take a bitwise and with") +
                  " a complement, write 'a " + word + " b~'"
                : next == "..."
                ? "remove the space before '" + word + "'; for a fold over '" + word + "', write '" +
                  (fold.empty() ? "(... " + word + " xs)" : words.as_written(fold)) + "'"
                : "remove the space before '" + word + "'; to " + (times ? "multiply" : "take a bitwise and") +
                  ", write the right operand with postfix operators, as 'a " + word + " p*'";
            return "this '" + word + "' is a postfix " + (times ? "dereference" : "address-of") +
                " of the operand before it, not a binary '" + word + "' - " + advice;
        });
    }

    [[nodiscard]] auto pointer_arithmetic() const -> fault {
        const auto step = context_.checks_pointers ? find_address_arithmetic(tree_) : std::nullopt;
        if (!step) return {};
        return problem(pointer_arithmetic_code, *step, [](const problem_words& words) {
            return words.word + std::string{pointer_arithmetic_message};
        });
    }

    // The range that a bound `node` holds outside brackets, by its operator.
    [[nodiscard]] static auto range_in_bound(const expression& node) -> std::optional<std::size_t> {
        if (node.kind == expression_kind::range) return node.op;
        if (node.kind != expression_kind::binary && node.kind != expression_kind::prefix &&
            node.kind != expression_kind::is_as) {
            return std::nullopt;
        }
        for (const auto& child : node.children) {
            if (const auto found = range_in_bound(child)) return found;
        }
        return std::nullopt;
    }

    // `1 ..< 3 ..< 5`: a range's last bound holds another range.
    [[nodiscard]] auto chained_range() const -> fault {
        const auto found = first_in(tree_.root, [](const expression& node) {
            return node.kind == expression_kind::range && node.children.size() == 2 ? range_in_bound(node.children[1])
                                                                                    : std::nullopt;
        });
        if (!found) return {};
        return problem("chained-range", *found,
                       "a range does not chain: its last bound is no range - parenthesize a range used as a bound");
    }

    // A requirement that does not parse, as `a + ;` in `requires (a: T) { a + ; }`:
    // its first token outside the parts that parse, other than the words and
    // braces of a requirement.
    [[nodiscard]] auto requirement() const -> fault {
        const auto found = first_in(tree_.root, [&](const expression& node) -> std::optional<std::size_t> {
            if (node.kind != expression_kind::requirement || node.children.size() != 1 ||
                node.children.front().kind != expression_kind::sequence) {
                return std::nullopt;
            }
            constexpr auto words = std::array<std::string_view, 6>{"requires", "typename", "noexcept", "{", "}", "->"};
            const auto& parts = node.children.front();
            auto child = parts.children.begin();
            for (auto at = parts.first; at < parts.last; ++at) {
                while (child != parts.children.end() && child->last <= at) ++child;
                if (child != parts.children.end() && child->first <= at) continue;
                if (std::ranges::find(words, keyword_text(tokens_[at])) == words.end()) return at;
            }
            return std::nullopt;
        });
        if (!found) return {};
        return incomplete(*found);
    }

    // `xs...;` or `x := 1 + xs...;`: an expansion that ends a statement or a
    // value is a list, which neither is.
    [[nodiscard]] auto expansion_value() const -> fault {
        constexpr auto code = std::string_view{"expansion-value"};
        constexpr auto text_of = std::string_view{
            "a pack expansion '...' is a list of values, so it is an item of a list, as in 'f(xs...)' - to "
            "combine the values, write a fold, as '(xs + ...)'"};
        const auto expanded = [&](const expression& node) {
            return node.kind == expression_kind::postfix && text(node.op) == "...";
        };
        const auto& root = tree_.root.kind == expression_kind::sequence && tree_.root.children.size() == 1
            ? tree_.root.children.front() : tree_.root;
        if (const auto found = first_in(root, [&](const expression& node) {
                return node.kind == expression_kind::inspect && !node.children.empty() && expanded(node.children.front())
                    ? std::optional{node.children.front().op} : std::nullopt;
            })) {
            return problem(code, *found, text_of);
        }
        // The value assigned, as in `x := xs...;`, is no statement; `Bs... = xs...;`
        // initializes a pack of bases.
        const auto* last = &root;
        auto value = !context_.statement;
        while ((last->kind == expression_kind::binary || last->kind == expression_kind::prefix ||
                last->kind == expression_kind::assignment) && !last->children.empty() &&
               !(last->kind == expression_kind::assignment && expanded(last->children.front()))) {
            value = value || last->kind == expression_kind::assignment;
            last = &last->children.back();
        }
        if (!expanded(*last) || last->op + 1 != root.last || text(last->first) == "sizeof") return {};
        if (value) return problem(code, last->op, text_of);
        auto found = problem("expansion-statement", last->op, [](const problem_words& words) {
            return "a pack expansion is not a statement - write '_ = (" + words.as_written(words.word) +
                ", ...);' to evaluate each element";
        });
        found.word = written(root.first, last->op);
        // A fold's operand is a prefix expression.
        if (root.kind == expression_kind::binary ||
            (!last->children.empty() && last->children.front().kind == expression_kind::binary)) {
            found.word = "(" + found.word + ")";
        }
        return found;
    }

    // `a .. b` and `1..f()`: a `..` spaced on its line, or one after a
    // number, is meant as a range; a line break, as before `..f()` in a
    // chain of calls, is not a space.
    [[nodiscard]] auto range_dots() const -> fault {
        const auto spaced = [&](std::size_t at) {
            const auto& leading = tokens_[at].leading;
            return !leading.empty() && leading.find('\n') == std::string::npos;
        };
        for (auto index = std::size_t{1}; index + 1 < tokens_.size(); ++index) {
            if (text(index) == ".." &&
                (spaced(index) || spaced(index + 1) || is(index - 1, expression_token_kind::number))) {
                return problem("range-dots", index,
                               "'..' is a member call, as 'x..f()', written without spaces; a range is written "
                               "'..<' or '..='");
            }
        }
        return {};
    }

    [[nodiscard]] auto expansion_operand() const -> fault {
        const auto expansion = find_expansion_operand(tree_);
        if (!expansion) return {};
        return problem("expansion-operand", *expansion,
                       "a pack expansion '...' ends the list item it expands, so no operator, call or member "
                       "access follows it - expand the whole item, as '(xs + 1)...'");
    }

    [[nodiscard]] auto type_operand() const -> fault {
        const auto type = find_type_operand(tree_);
        if (!type) return {};
        const auto at = type->token;
        auto found = type->after_is
            ? problem("type-after-is", at, [](const problem_words& words) {
                  return "'" + words.word + "' is a type, not a value - 'v is T' tests one type; to test "
                      "several, write 'v is A || v is B'";
              })
            : problem(type_as_operand_code, at, [](const problem_words& words) {
                  return "'" + words.word + "' is a type, not a value";
              });
        if (tokens_[at].type_marker) {
            found.word.clear();
            for (auto index = at; index < type->last; ++index) {
                found.word += tokens_[index].text;
                if (tokens_[index].type_marker || tokens_[index].text == "const") found.word += ' ';
            }
        }
        if (type->after_is) return found;
        // `v<int>>0`: the `>` that would close `v<int` joins the next `>` or `=`.
        const auto joined = [&](std::size_t index) {
            return (text(index) == ">" || text(index) == "=") && tokens_[index].leading.empty();
        };
        if (at >= 2 && text(at - 1) == "<" && text(at + 1) == ">" && joined(at + 2) && is_identifier(at - 2)) {
            auto rest = std::string{};
            auto index = at + 2;
            while (joined(index)) rest += text(index++);
            const auto separated = tokens_[at - 2].text + "<" + tokens_[at].text + "> " + rest +
                (index < tokens_.size() ? " " + tokens_[index].text : std::string{});
            found.message = [separated](const problem_words& words) {
                return "'" + words.word + "' is a type, not a value - a '>' joined to the next token does not end "
                    "a template argument list; write '" + words.as_written(separated) + "'";
            };
        }
        // `(double) x` is a C cast.
        else if (at > 0 && at + 2 < tokens_.size() && text(at - 1) == "(" && text(at + 1) == ")" &&
                 (!is_punctuation(at + 2) || text(at + 2) == "(")) {
            found.message = [](const problem_words& words) {
                return "'(" + words.word + ")' is a C-style cast, which is not supported in Cpp2 - use 'expr as " +
                    words.word + "' instead, which allows only type-safe conversions; to opt into possibly-lossy "
                    "narrowing conversions, use 'unchecked_narrow<" + words.word + ">(expr)'";
            };
        }
        return found;
    }

    // Whether a bool may match what an `is` tests for: not a type, nor a
    // literal other than `true` and `false`.
    [[nodiscard]] auto may_match_bool(const expression& tested) const -> bool {
        const auto* value = &tested;
        while (value->kind == expression_kind::group && value->children.size() == 1) value = &value->children.front();
        if (value->kind == expression_kind::literal) return text(value->first) == "true" || text(value->first) == "false";
        return value->kind != expression_kind::sequence;
    }

    // `x is 5 + 1` and `!x is T`: an `is` test gives a bool, so without
    // parentheses it is an operand only of the operators that take bools; and
    // `!x` is a bool, so `T` must be something that a bool may match.
    [[nodiscard]] auto is_operand() const -> fault {
        if (!context_.evaluated) return {};
        const auto is_test = [&](const expression& node) {
            return node.kind == expression_kind::pattern_test ||
                (node.kind == expression_kind::is_as && text(node.op) == "is");
        };
        const expression* test = nullptr;
        auto by = std::string{};
        const auto at = first_in(tree_.root, [&](const expression& node) -> std::optional<std::size_t> {
            if (is_test(node)) {
                const auto& subject = node.children.front();
                const auto& tested = node.kind == expression_kind::pattern_test ? node.children[1].children.front()
                                                                                : node.children[1];
                if (subject.kind != expression_kind::prefix || text(subject.op) != "!" || may_match_bool(tested)) {
                    return std::nullopt;
                }
                test = &node;
                return subject.op;
            }
            if (node.kind != expression_kind::binary) return std::nullopt;
            for (auto index = std::size_t{0}; index < node.children.size(); ++index) {
                if (!is_test(node.children[index])) continue;
                by = binary_operator(tokens_, node, std::max(index, std::size_t{1}));
                if (is_logical_operator(by)) return std::nullopt;
                test = &node.children[index];
                return node.children[index].op;
            }
            return std::nullopt;
        });
        if (!at) return {};
        const auto whole = written(test->first, test->last);
        auto message = by.empty()
            ? "this is '(" + written(test->first, test->op) + ") is ...', which tests a bool - write '!(" +
                  written(test->first + 1, test->last) + ")'"
            : "'is' binds more tightly than '" + by + "', so this is '(" + whole + ")' with '" + by +
                  "' - write the parentheses that you mean";
        return problem("is-operand", *at, [message = std::move(message)](const problem_words&) { return message; });
    }

    // A word before an operand that marks how an argument is passed.
    [[nodiscard]] auto argument_marker() const -> fault {
        if (!operand_ || braced_ || *operand_ == 0) return {};
        constexpr auto code = std::string_view{argument_passing_code};
        const auto at = *operand_ - 1;
        const auto word = text(at);
        const auto in_list = at >= 1 && (text(at - 1) == "(" || text(at - 1) == ",");
        const auto whole = in_list || at == 0 || text(at - 1) == "=";
        if (word == "typename") return problem(cpp1_typename_code, at, cpp1_typename_message);
        // A parameter passing style other than these marks no argument, as `f(inout x)`.
        if (in_list && passing_style_of(word) && !is_one_of(word, argument_passing_words)) {
            // `(inout x := v)` inside an expression is a misplaced statement parameter.
            // Expression text lexes `:=` as `:` and `=`.
            if (text(at + 2) == ":" && text(at + 3) == "=" && tokens_[at + 3].leading.empty()) {
                return misplaced_parameter(at, tokens_[at + 1].text);
            }
            return problem(code, at, [](const problem_words& words) {
                return "'" + words.word + "' cannot mark an argument - an argument is marked only 'out', 'move', "
                    "'copy' or 'forward'";
            });
        }
        // `f(move 3)`: a marker followed by an operand other than a name.
        if (whole && !is_identifier(*operand_) && is_one_of(word, argument_passing_words)) {
            return problem(code, at, [](const problem_words& words) {
                return "'" + words.word + "' must be followed by a name or expression that names an object";
            });
        }
        // `y = a + move x;`: a marker of a part of a value.
        if (!in_list && is_identifier(*operand_) && is_one_of(word, value_passing_words)) {
            return problem(code, at, [name = tokens_[*operand_].text](const problem_words& words) {
                const auto marked = words.word + " " + words.as_written(name);
                return "'" + words.word + "' marks a whole value, as 'f(" + marked + ")' or 'y = " + marked +
                    "' - elsewhere, write '(" + marked + ")'";
            });
        }
        return {};
    }

    // `g(move xs + s ...)`: `move`, `copy` and `forward` mark the whole argument, so
    // a pack expanded inside it would be expanded inside the marker.
    [[nodiscard]] auto marked_expansion() const -> fault {
        const auto found = first_in(tree_.root, [&](const expression& node) -> std::optional<std::size_t> {
            if (node.kind != expression_kind::argument || node.children.empty() ||
                text(node.op) == "out") {
                return std::nullopt;
            }
            const auto& operand = node.children.front();
            if (operand.kind == expression_kind::postfix && text(operand.op) == "...") return std::nullopt;
            for (auto at = operand.first; at < operand.last; ++at) {
                if (text(at) == "...") return node.op;
            }
            return std::nullopt;
        });
        if (!found) return {};
        return problem(argument_passing_code, *found, [name = tokens_[*found + 1].text](const problem_words& words) {
            return "'" + words.word + "' marks the whole argument, so the pack expansion would be inside it - write '(" +
                words.word + " " + words.as_written(name) + ")' inside the expanded expression";
        });
    }

    // `(x := v)` inside an expression is a misplaced statement parameter too.
    [[nodiscard]] auto statement_parameter() const -> fault {
        for (auto at = std::size_t{1}; at + 2 < tokens_.size(); ++at) {
            if (is_identifier(at) && text(at + 1) == ":" && text(at + 2) == "=" && tokens_[at + 2].leading.empty()) {
                const auto passing = at > 1 && (text(at - 1) == "copy" || text(at - 1) == "move") ? at - 1 : at;
                if (text(passing - 1) == "(" || text(passing - 1) == ",") return misplaced_parameter(passing, tokens_[at].text);
            }
        }
        return {};
    }

    [[nodiscard]] auto second_operand() const -> fault {
        if (!operand_) return {};
        if (braced_) return braced(*operand_);
        return problem("juxtaposed-operands", *operand_, [](const problem_words& words) {
            const auto& word = words.word;
            if (word == "next") {
                return std::string{"'next' follows the condition of a 'while' or 'for' loop - is 'while' missing "
                                   "before the condition?"};
            }
            if (const auto spelled = alternative_operator(word); !spelled.empty()) {
                return "'" + word + "' is a name in Cpp2, not an operator - write '" + std::string{spelled} + "'";
            }
            return "unexpected text '" + word + "' after an expression - is an operator or ';' missing?";
        });
    }

    // `x as T.f()`: a postfix operator, or `x as int*`: a Cpp1 declarator,
    // where no operand follows the `*`s, after the type of `is` or `as`.
    [[nodiscard]] auto operator_after_type() const -> fault {
        const auto at = unparsed_.front();
        constexpr auto postfixes = std::array<std::string_view, 5>{".", "..", "[", "++", "--"};
        auto after_stars = at;
        while (text(after_stars) == "*") ++after_stars;
        const auto next = text(after_stars);
        const auto declarator = after_stars > at &&
            (next.empty() || next == ")" || next == "," || next == ";" || next == "]");
        if (!declarator && std::ranges::find(postfixes, text(at)) == postfixes.end()) return {};
        const auto tests = first_in(tree_.root, [&](const expression& node) {
            return node.kind == expression_kind::is_as && node.last == at ? std::optional{node.first} : std::nullopt;
        });
        if (!tests) return {};
        auto word = std::string{};
        for (auto before = at; before-- > 0 && word.empty();) {
            const auto keyword = keyword_text(tokens_[before]);
            if (keyword == "is" || keyword == "as") word = keyword;
        }
        if (declarator) {
            return problem("cpp1-declarator-after-is-as", at, [word](const problem_words&) {
                return "'*' cannot follow the type after '" + word + "' - a pointer type is written '*T', as in 'x " +
                    word + " *T'";
            });
        }
        return problem("postfix-after-is-as", at, [word](const problem_words& words) {
            return "'" + words.word + "' cannot follow the type after '" + word + "' - to apply it to the result, "
                "parenthesize the '" + word + "' expression, as in '(x " + word + " T)" + words.word + "'";
        });
    }

    // Whether the unparsed token `at`, before another, is an operator whose
    // operand does not parse: an assignment, or one before a parenthesized,
    // inspect or typed operand. The operand's first token is the error.
    [[nodiscard]] auto before_operand(std::size_t at) const -> bool {
        constexpr auto brackets = std::string_view{"()[]{};"};
        const auto word = text(at);
        const auto next = keyword_text(tokens_[at + 1]);
        return is_assignment_operator(word) ||
            (is_punctuation(at) && !(word.size() == 1 && brackets.find(word[0]) != std::string_view::npos) &&
             (next == "(" || next == "inspect" || next == ":"));
    }

    // `g(1, ...)`: a `...` that is a whole item of the list that `end` closes
    // has no operand to expand or fold, but in `(a + xs, ...)` or
    // `(..., a + xs)`, a group of two items that no call holds, it is a comma
    // fold whose operand is binary.
    [[nodiscard]] auto lone_ellipsis(std::size_t begin, std::size_t end) const -> fault {
        for (auto at = begin; at < end; ++at) {
            const auto before = text(at - 1);
            const auto after = text(at + 1);
            if (text(at) != "..." || !is_unparsed(at) || !(before == "(" || before == ",") ||
                !(after == ")" || after == ",")) {
                continue;
            }
            const auto open = before == "(" ? std::optional{at - 1}
                : after == ")" ? detail::bracket_open(tokens_, 0, at + 1) : std::nullopt;
            const auto close = open ? close_of(*open) : std::nullopt;
            const auto folds = close && (*open == 0 ||
                (is_punctuation(*open - 1) && text(*open - 1) != ")" && text(*open - 1) != "]" && text(*open - 1) != ">"));
            auto commas = 0;
            for (auto item = open.value_or(0) + 1, depth = std::size_t{0}; folds && item < *close; ++item) {
                const auto word = text(item);
                if (word == "(" || word == "[" || word == "{") ++depth;
                else if ((word == ")" || word == "]" || word == "}") && depth > 0) --depth;
                else if (word == "," && depth == 0) ++commas;
            }
            return folds && commas == 1 ? fold_operand(before == "," ? at - 1 : at) : incomplete(at);
        }
        return {};
    }

    // Otherwise the first token outside every parsed expression, past the
    // operators whose operand does not parse and the brackets that hold one that does not.
    [[nodiscard]] auto unparsed_token() const -> fault {
        if (unparsed_.empty()) return {};
        for (const auto at : unparsed_) {
            if (leading_dot_number(at)) return incomplete(at);
        }
        if (auto found = operator_after_type()) return found;
        // The close of the innermost unparsed bracket that holds `first`.
        auto holder = std::optional<std::size_t>{};
        auto first = unparsed_.begin();
        for (;;) {
            const auto next = std::next(first);
            if (next != unparsed_.end() && *next == *first + 1 && before_operand(*first)) {
                ++first;
                continue;
            }
            // A typed value `:T = v` whose value does not parse: the value holds the error.
            if (text(*first) == ":") {
                constexpr auto ends_type = std::string_view{"=,;(){}[]"};
                const auto equals = std::find_if(next, unparsed_.end(), [&](std::size_t at) {
                    return ends_type.find(text(at)) != std::string_view::npos;
                });
                if (equals != unparsed_.end() && text(*equals) == "=" && std::next(equals) != unparsed_.end()) {
                    first = std::next(equals);
                    continue;
                }
            }
            // A `,` between parsed items of a list that does not parse
            // separates them; a later token is why the list does not.
            if (next != unparsed_.end() && holder && *first < *holder && text(*first) == "," &&
                !is_unparsed(*first - 1) && !is_unparsed(*first + 1)) {
                ++first;
                continue;
            }
            // An unparsed `(` or `[` left open is the error; one closed holds it.
            if (text(*first) != "(" && text(*first) != "[") break;
            const auto close = close_of(*first);
            if (!close) {
                return text(*first) == "(" ? open_parenthesis(*first)
                                           : problem(unmatched_open_bracket_code, *first, "expected ']'");
            }
            if (next == unparsed_.end() || *next > *close) break;
            holder = close;
            ++first;
        }
        const auto at = *first;
        // An inspect expression that does not parse holds the problem.
        if (keyword_text(tokens_[at]) == "inspect") {
            if (auto found = inspect(at)) return found;
        }
        if (holder) {
            if (auto found = lone_ellipsis(at, *holder)) return found;
        }
        // `(xs > 0 && ...)`: a fold operand is a prefix expression. The `...`
        // has an operator and an operand on each side it has one.
        if (const auto ellipsis = text(at) == "..." ? at : at + 1;
            holder && ellipsis >= 1 && ellipsis + 1 < tokens_.size() && text(ellipsis) == "..." &&
            (text(ellipsis - 1) == "(" || (ellipsis >= 2 && text(ellipsis - 2) != "(")) &&
            (text(ellipsis + 1) == ")" || text(ellipsis + 2) != ")")) {
            // `f(1, xs + ...)`: a fold that is one item of a list.
            const auto in_list = text(ellipsis - 1) == "," || text(ellipsis + 1) == "," ||
                (ellipsis >= 3 && text(ellipsis - 3) == ",") || text(ellipsis + 3) == ",";
            return in_list ? fold_parentheses(at) : fold_operand(at);
        }
        // `return xs + ...;` or `... + xs`: a fold outside its own parentheses,
        // an operator between an operand and the `...`.
        const auto operand_at = [&](std::size_t index, std::string_view bracket) {
            return index < tokens_.size() && (!is_punctuation(index) || text(index) == bracket);
        };
        const auto is_operator = [&](std::size_t index) {
            return is_punctuation(index) && text(index) != "..." && text(index) != "(" && text(index) != ")";
        };
        if (!holder &&
            ((is_operator(at) && text(at + 1) == "..." && at >= 1 && operand_at(at - 1, ")")) ||
             (text(at) == "..." && is_operator(at + 1) && operand_at(at + 2, "(")))) {
            return fold_parentheses(at);
        }
        return text(at) == "{" ? braced(at) : incomplete(at);
    }

    // Whether `() = x` or `(a: int) = a`, whose `=` is at `assignment`, lacks
    // the `:` of a function expression.
    [[nodiscard]] auto lacks_colon(std::size_t assignment) const -> bool {
        if (assignment < 2 || text(assignment - 1) != ")") return false;
        auto open = assignment - 1;
        for (auto depth = 0; open > 0; --open) {
            depth += text(open) == ")" ? 1 : text(open) == "(" ? -1 : 0;
            if (depth == 0) break;
        }
        return text(open) == "(" &&
            (open + 2 == assignment || (is_identifier(open + 1) && text(open + 2) == ":"));
    }

    [[nodiscard]] auto value_assignment() const -> fault {
        const auto assignment = find_value_assignment(tree_, context_.statement);
        if (!assignment) return {};
        return problem("chained-assignment", *assignment, lacks_colon(*assignment)
            ? "a function expression begins with ':', as ':(parameters) = body' - is its ':' missing?"
            : in_fold(tree_, *assignment)
            ? "an assignment is not a value, also in a fold - fold a call instead, as '(v.push_back(xs), ...)'"
            : "an assignment is not a value - write it as its own statement, before the expression that uses it");
    }

    // For `f<a && b>()` or `f<8 >> 1>()`, whose `()` is at `group`, the call
    // meant, else empty: a template argument list ends before `&&` or `||` and
    // at the first `>`, so the `<` and `>` compare and `()` is left alone.
    [[nodiscard]] auto compared_template_call(std::size_t group) const -> std::string {
        if (group < 4 || text(group - 1) != ">") return {};
        auto open = group - 1;
        auto logical = false;
        while (open > 0 && text(open - 1) != "<" && !detail::is_close_bracket(text(open - 1)) && text(open - 1) != ",") {
            --open;
            const auto word = text(open);
            logical = logical || is_logical_operator(word) || word == ">" || word == ">>";
        }
        if (!logical || open < 2 || !is_identifier(open - 2)) return {};
        auto call = tokens_[open - 2].text + "<(";
        for (auto at = open; at + 1 < group; ++at) {
            if (at != open && !tokens_[at].leading.empty()) call += ' ';
            call += written_text(tokens_[at]);
        }
        return call + ")>()";
    }

    [[nodiscard]] auto comma_list() const -> fault {
        const auto group = find_comma_list(tree_, context_.list);
        if (!group) {
            const auto item = tree_.grammar.comprehension ? find_list_range_item(tree_, false) : std::nullopt;
            if (!item) return {};
            return problem(deduced_list_code, *item, list_range_item_message);
        }
        if (text(*group + 1) == ")") {
            const auto call = compared_template_call(*group);
            if (call.empty()) {
                return problem(empty_list_code, *group,
                               "an empty list '()' has no type here - it is a default value where a list of a known "
                               "type goes, or an argument of 'f(...)' but not of 'x.f(...)'; write a typed value "
                               "':T = ()'");
            }
            return problem(empty_list_code, *group, [call](const problem_words& words) {
                return "a template argument list ends before '&&' or '||' and at the first '>', so this '<' and '>' "
                    "compare and '()' is an empty list - to pass the value as a template argument, parenthesize it: '" +
                    words.as_written(call) + "'";
            });
        }
        const auto before = *group > 0 ? std::string{text(*group - 1)} : std::string{};
        if (before != "*" && before != "&") {
            return problem(comma_operator_code, *group,
                           "Cpp2 has no comma operator, and a list '(a, b)' is not one value here - write a typed "
                           "value ':T = (a, b)', or each expression as its own statement");
        }
        return problem(comma_operator_code, *group, [before](const problem_words&) {
            return "Cpp2 has no comma operator, and a list '(a, b)' is not one value here - '" + before +
                "' before '(' is binary; to call 'p" + before + "', write '(p" + before + ")(a, b)'";
        });
    }

    [[nodiscard]] auto interpolation() const -> fault {
        for (auto index = std::size_t{0}; index < tokens_.size(); ++index) {
            if (!is(index, expression_token_kind::string)) continue;
            const auto interpolations = interpolated_expressions(text(index));
            for (std::size_t ordinal = 0; ordinal < interpolations.size(); ++ordinal) {
                if (auto found = interpolation(index, ordinal, interpolations[ordinal])) return found;
            }
        }
        return {};
    }

    // The problem of `nested`, interpolation `ordinal` of the literal `index`.
    [[nodiscard]] auto interpolation(std::size_t index, std::size_t ordinal, const std::string& nested) const -> fault {
        const auto literal = text(index);
        if (nested.find_first_not_of(" \t\r\n") == std::string::npos) {
            auto found = problem("empty-interpolation", index,
                                 "a string interpolation '(...)$' needs an expression inside its parentheses");
            found.offset = interpolated_offset(literal, ordinal, 0) - 1;
            found.word = "(" + nested + ")$";
            return found;
        }
        const auto parsed = parse_expression_text(nested, tree_.grammar);
        const auto comment = [](const std::string& space) { 
            return space.find("//") != std::string::npos || space.find("/*") != std::string::npos;
        };
        if (comment(parsed.trailing) || std::ranges::any_of(parsed.tokens, comment, &expression_token::leading)) {
            auto found = problem("interpolation-comment", index,
                                 "a comment is not allowed in a string interpolation '(...)$', which is text of the "
                                 "string");
            found.offset = interpolated_offset(literal, ordinal, 0) - 1;
            return found;
        }
        const auto context = expression_context{.checks_pointers = context_.checks_pointers, .is_pack = context_.is_pack};
        auto inside = problem_finder{parsed, context};
        auto inner = inside.find().problem;
        // An interpolation is an expression, which no `;` ends.
        if (!inner && !parsed.root.children.empty() && parsed.root.children.back().last < parsed.tokens.size()) {
            inner = inside.incomplete(parsed.root.children.back().last);
        }
        if (!inner) return {};
        inner->offset = interpolated_token_offset(literal, ordinal, parsed, inner->token, inner->offset.value_or(0));
        inner->token = index;
        return inner;
    }

    // A Cpp1 declaration keyword, as in `x := inline;`, is no operand.
    [[nodiscard]] auto specifier() const -> fault {
        constexpr auto specifiers = std::array<std::string_view, 14>{
            "asm", "auto", "constinit", "explicit", "export", "extern", "friend", "inline",
            "mutable", "register", "thread_local", "typedef", "virtual", "volatile"};
        for (auto index = std::size_t{0}; index < tokens_.size(); ++index) {
            if (is_keyword(index, text(index)) && std::ranges::find(specifiers, text(index)) != specifiers.end() &&
                (index == 0 || (text(index - 1) != "." && text(index - 1) != ".." && text(index - 1) != "::"))) {
                return problem(cpp1_specifier_code, index, [](const problem_words& words) {
                    return "'" + words.word + "' is a Cpp1 declaration keyword, which is not part of an expression";
                });
            }
        }
        return {};
    }

    // The first of `stops` at or after `at` outside brackets, or the end.
    [[nodiscard]] auto find_stop(std::size_t at, std::initializer_list<std::string_view> stops) const -> std::size_t {
        for (auto depth = 0; at < tokens_.size(); ++at) {
            const auto word = text(at);
            if (depth == 0 && std::ranges::find(stops, word) != stops.end()) break;
            if (word == "(" || word == "[" || word == "{") ++depth;
            else if (word == ")" || word == "]" || word == "}") --depth;
            if (depth < 0) return tokens_.size();
        }
        return at;
    }

    // The problem of the expression in [begin, end), or of its absence at
    // `end`; one that does not parse without a problem, as an inspect in it
    // that validation reports, is validated.
    [[nodiscard]] auto part(std::size_t begin, std::size_t end) const -> fault {
        if (begin == end) return incomplete(end);
        const auto parsed = parse_expression_text(spaced_text(tokens_, begin, end), tree_.grammar);
        if (parsed.tokens.size() != end - begin) return {};
        auto context = context_;
        context.statement = false;
        context.list = true;
        auto found = problem_finder{parsed, context}.find();
        if (!found.problem) return find_unparsed_tokens(parsed).empty() ? fault{} : fault::by_validation();
        found.problem->token += begin;
        return found;
    }

    // Why the inspect expression at `start` does not parse: the first
    // problem in its subject, an alternative's value pattern or value, an empty
    // pattern or value, or, when its alternatives are malformed, what
    // validation reports.
    [[nodiscard]] auto inspect(std::size_t start) const -> fault {
        const auto subject = start + 1 + (text(start + 1) == "constexpr" ? 1 : 0);
        const auto arrow = find_stop(subject, {"->", "{", ";"});
        if (text(arrow) != "->" || arrow == subject) return {};
        if (auto found = part(subject, arrow)) return found;
        auto at = find_stop(arrow + 1, {"{", ";"});
        if (text(at) != "{") return {};
        for (++at; at < tokens_.size() && text(at) != "}";) {
            if (text(at) != "is") return fault::by_validation();
            auto equals = find_stop(at + 1, {"=", ";", "{", "}", "if"});
            // A guard may hold braces.
            if (text(equals) == "if") equals = find_stop(equals + 1, {"=", ";", "}"});
            if (text(equals) != "=" || text(equals + 1) == "{" || equals == at + 1 || ends_pattern(text(at + 1))) {
                return fault::by_validation();
            }
            // A value pattern is parenthesized, without the commas of a tuple pattern;
            // validation reports any other pattern that does not parse.
            if (text(at + 1) == "(" && find_stop(at + 2, {")", ","}) == equals - 1) {
                if (auto found = part(at + 2, equals - 1)) return found;
            }
            else if (inspect_pattern_end(tokens_, at + 1, equals, tree_.grammar) < equals) {
                return fault::by_validation();
            }
            const auto end = find_stop(equals + 1, {";", "}"});
            if (text(end) != ";") return fault::by_validation();
            if (auto found = part(equals + 1, end)) return found;
            at = end + 1;
        }
        return {};
    }
};

}

auto find_expression_problem(const expression_text& text, const expression_context& context)
    -> std::optional<expression_problem> {
    return problem_finder{text, context}.find().problem;
}

}
