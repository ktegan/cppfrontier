#include "cpp1_expression_renderer.hpp"
#include "chain.hpp"
#include "declaration_bindings.hpp"
#include "known_types.hpp"
#include "brackets.hpp"
#include "cpp1_text.hpp"
#include "ir_walk.hpp"
#include "generated_members.hpp"
#include "lowering_detail.hpp"

#include <cppfrontier/ast.hpp>
#include <cppfrontier/decisions.hpp>
#include <cppfrontier/expression.hpp>
#include <cppfrontier/ir.hpp>
#include <cppfrontier/token.hpp>
#include <cppfrontier/type.hpp>

#include <algorithm>
#include <array>
#include <cctype>
#include <charconv>
#include <functional>
#include <map>
#include <numeric>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_set>
#include <utility>
#include <vector>

namespace cppfrontier {
namespace {

auto dependent_base_declaring(const scope_model& scopes, scope_point point,
                              std::string_view name, bool value = false) -> const type_id*;

// The `static_assert` message of an inspect alternative's value.
constexpr auto inspect_value_message =
    std::string_view{"inspect alternative value does not initialize the result type"};

// `text` without its line marks and the spaces that separate them; `back`
// gains the lines they go back, less those they go ahead.
auto without_line_marks(std::string_view text, std::ptrdiff_t& back) -> std::string {
    auto result = std::string{};
    for (auto position = std::size_t{0}; position < text.size();) {
        const auto found = detail::lexeme_at(text, position);
        auto end = std::max(found.end, position + 1);
        const auto rest = text.substr(position);
        const auto backward = rest.starts_with(line_back_prefix);
        const auto copy = rest.starts_with(line_copy_prefix) || rest.starts_with(line_resume_mark);
        if ((backward || copy || rest.starts_with(line_ahead_prefix)) &&
            (position == 0 || !detail::is_identifier_continue(text[position - 1]))) {
            while (end < text.size() && detail::is_identifier_continue(text[end])) ++end;
            auto lines = std::ptrdiff_t{0};
            if (!copy) {
                std::from_chars(text.data() + position +
                                    (backward ? line_back_prefix : line_ahead_prefix).size(),
                                text.data() + end, lines);
            }
            back += backward ? lines : -lines;
            // The space that separates the mark, or for a copy's mark the
            // spaces on each side.
            const auto popped = result.ends_with(' ');
            if (popped) result.pop_back();
            if ((copy || !popped) && end < text.size() && text[end] == ' ') ++end;
        }
        else {
            result.append(text, position, end - position);
        }
        position = end;
    }
    return result;
}

// What the arguments of a macro call leave to the mark after the call: the
// lines that their dropped line marks go back, and whether they hold a
// lambda, which is emitted without `#line` up to that mark.
struct macro_lines final {
    std::ptrdiff_t back = 0;
    bool lambda = false;
};

// `text` as one macro argument: parenthesized when it may hold a comma outside
// parentheses, as in template arguments, a braced list or a lambda's captures.
// A `#line` in a macro argument is undefined, so its line marks are dropped,
// and each function expression's name follows a `macro_lambda_mark`.
auto macro_argument(std::string text, macro_lines& lines) -> std::string {
    if (text.find(line_back_prefix) != std::string::npos ||
        text.find(line_ahead_prefix) != std::string::npos) {
        text = without_line_marks(text, lines.back);
    }
    // A function expression is a placeholder for a lambda, whose captures may hold commas.
    constexpr auto function_expression = std::string_view{"__cpp2_function_expression_"};
    auto comma = false;
    const auto marked = std::string{macro_lambda_mark} + " ";
    for (auto found = text.find(function_expression); found != std::string::npos;
         found = text.find(function_expression, found + function_expression.size())) {
        comma = lines.lambda = true;
        if (std::string_view{text}.substr(0, found).ends_with(marked)) continue;
        text.insert(found, marked);
        found += marked.size();
    }
    // A literal may hold parentheses, so any comma counts after one.
    const auto literal = text.find_first_of("\"'") != std::string::npos;
    auto depth = 0;
    for (const auto value : text) {
        if (value == '(') ++depth;
        else if (value == ')') --depth;
        else if (value == ',' && (depth == 0 || literal)) comma = true;
    }
    return comma ? "(" + text + ")" : text;
}

constexpr std::array support_names{
    std::string_view{"unchecked_narrow"}, std::string_view{"unchecked_cast"},
    std::string_view{"unchecked_cmp_less"}, std::string_view{"unchecked_cmp_less_eq"},
    std::string_view{"unchecked_cmp_greater"},
    std::string_view{"unchecked_cmp_greater_eq"}, std::string_view{"unchecked_div"},
    std::string_view{"unchecked_dereference"}, std::string_view{"unchecked_subscript"},
    std::string_view{"unchecked_offset"}, std::string_view{"unchecked_difference"},
    std::string_view{"finally"}, std::string_view{"cpp1_ref"},
    std::string_view{"cpp1_rvalue_ref"},
};

// Support names of `-checked-arithmetic`.
constexpr std::array wrapping_names{
    std::string_view{"wrapping_add"}, std::string_view{"wrapping_sub"},
    std::string_view{"wrapping_mul"},
};

// Whether the Cpp1 type `type` is arithmetic, so that a constant converts to it
// without narrowing only before it is forwarded: a fundamental type, a Cpp2
// alias, or a `<cstdint>` or `<cstddef>` alias, qualified or not.
auto is_arithmetic_type(std::string_view type) -> bool {
    if (type.starts_with("::")) type.remove_prefix(2);
    if (type.starts_with("cpp2::")) return !cpp1_fundamental_spelling(type.substr(6)).empty();
    if (type.starts_with("std::")) type.remove_prefix(5);
    static constexpr auto single_words = std::array<std::string_view, 8>{
        "bool", "float", "wchar_t", "char8_t", "char16_t", "char32_t", "size_t", "ptrdiff_t"};
    if (std::find(single_words.begin(), single_words.end(), type) != single_words.end()) {
        return true;
    }
    // `[u]int{8,16,32,64}_t`, with `_least` or `_fast`, and `[u]int{max,ptr}_t`.
    if (auto rest = type.substr(type.starts_with('u') ? 1 : 0); rest.starts_with("int")) {
        rest.remove_prefix(3);
        const auto least = rest.starts_with("_least");
        const auto sized = least || rest.starts_with("_fast");
        if (sized) rest.remove_prefix(least ? 6 : 5);
        if (rest == "8_t" || rest == "16_t" || rest == "32_t" || rest == "64_t" ||
            (!sized && (rest == "max_t" || rest == "ptr_t"))) {
            return true;
        }
    }
    auto words = 0;
    for (auto position = std::size_t{0}; position < type.size();) {
        const auto end = std::min(type.find(' ', position), type.size());
        if (!is_cpp1_fundamental_word(type.substr(position, end - position))) return false;
        ++words;
        position = end + 1;
    }
    return words > 0;
}

// Whether `text` ends with a number, whose pp-number a following sign would
// continue after an `e` or `p`.
auto ends_with_number(std::string_view text) -> bool {
    auto start = text.size();
    while (start > 0 && (detail::is_identifier_continue(text[start - 1]) ||
                         text[start - 1] == '.' || text[start - 1] == '\'')) {
        --start;
    }
    return start < text.size() && std::isdigit(static_cast<unsigned char>(text[start])) != 0;
}

// Whether `text` is a decimal or octal integer literal, as upstream's DecimalLiteral.
auto is_integer_literal(std::string_view text) -> bool {
    return detail::integer_literal_suffix(text) &&
        (text.size() < 2 || std::string_view{"xXbB"}.find(text[1]) == std::string_view::npos);
}

}  // namespace

// Whether `type` is a known integer type: a Cpp2 or Cpp1 fundamental integer
// spelling (not `bool` or a wide character type), or a `<cstdint>` name such
// as `std::int64_t` or `std::size_t`, possibly `const`. Pointers are not.
auto is_integer_type(const type_id& type) -> bool {
    if (pointer_depth(type) != 0) return false;
    const auto& core = type.core();
    auto text = std::string_view{core.text};
    if (core.kind == type_kind::fundamental) {
        if (const auto cpp1 = cpp1_fundamental_spelling(text); !cpp1.empty()) text = cpp1;
        if (text == "size_t") return true;
    }
    else if (core.kind != type_kind::name) {
        return false;
    }
    if (text.starts_with("std::")) text.remove_prefix(5);
    static constexpr auto cstdint_names = std::array<std::string_view, 14>{
        "int8_t", "int16_t", "int32_t", "int64_t", "uint8_t", "uint16_t", "uint32_t",
        "uint64_t", "size_t", "ptrdiff_t", "intptr_t", "uintptr_t", "intmax_t", "uintmax_t"};
    if (std::find(cstdint_names.begin(), cstdint_names.end(), text) != cstdint_names.end()) {
        return true;
    }
    if (core.kind != type_kind::fundamental) return false;
    auto words = 0;
    for (auto position = std::size_t{0}; position < text.size();) {
        const auto end = std::min(text.find(' ', position), text.size());
        if (!is_cpp1_fundamental_word(text.substr(position, end - position)) ||
            text.substr(position, end - position) == "double") {
            return false;
        }
        ++words;
        position = end + 1;
    }
    return words > 0;
}

namespace {

// Whether the number token `text` is an integer literal, including a hexadecimal
// or binary one.
auto is_integer_literal_token(std::string_view text) -> bool {
    return detail::integer_literal_suffix(text).has_value();
}

// The expression that the ordinary-string interpolation text [begin, end) spells.
auto unescape_interpolation(std::string_view literal, std::size_t begin, std::size_t end)
    -> std::string {
    auto chunk = std::string{};
    detail::read_interpolation(literal, begin, end, false, [&](char value, std::size_t, bool) {
        chunk += value;
        return false;
    });
    return chunk;
}

// `expression` with each comment replaced by a space: a line comment in an
// interpolation would otherwise end the Cpp1 line after it.
auto without_comments(std::string_view expression) -> std::string {
    auto result = std::string{};
    for (auto position = std::size_t{0}; position < expression.size();) {
        const auto found = detail::lexeme_at(expression, position);
        const auto end = std::max(found.end, position + 1);
        if (found.kind == detail::lexeme_kind::line_comment ||
            found.kind == detail::lexeme_kind::block_comment) {
            result += ' ';
        }
        else {
            result.append(expression, position, end - position);
        }
        position = end;
    }
    return result;
}

}  // namespace

// The mark after text that goes back `lines` source lines, or nothing.
auto lines_back(std::ptrdiff_t lines) -> std::string {
    return lines <= 0 ? std::string{}
                      : " " + std::string{line_back_prefix} + std::to_string(lines) + " ";
}

// `text`, copied from source line `line`, between the marks that place it on
// that line; unchanged if `line` is 0.
auto on_copied_line(std::uint32_t line, std::string text) -> std::string {
    if (line == 0 || text.empty()) return text;
    return " " + std::string{line_copy_prefix} + std::to_string(line) + " " + text + " " +
        std::string{line_resume_mark} + " ";
}

// `marked` on one line, for an unevaluated copy after which the text keeps its
// lines: each comment, and each line break with the indentation after it, is
// a space, and line marks are dropped. A raw string keeps its line breaks.
auto on_one_line(std::string_view marked) -> std::string {
    auto back = std::ptrdiff_t{0};
    const auto text = without_line_marks(marked, back);
    auto result = std::string{};
    for (auto position = std::size_t{0}; position < text.size();) {
        const auto found = detail::lexeme_at(text, position);
        auto end = std::max(found.end, position + 1);
        if (found.kind == detail::lexeme_kind::line_comment ||
            found.kind == detail::lexeme_kind::block_comment || text[position] == '\n') {
            if (text[position] == '\n') end = std::min(text.find_first_not_of(" \t", end), text.size());
            result += ' ';
        }
        else {
            result.append(text, position, end - position);
        }
        position = end;
    }
    return result;
}

// The mark after `copy`, from `on_one_line`, that goes back over the line
// breaks it keeps in a raw string, or nothing.
auto lines_back(std::string_view copy) -> std::string {
    return lines_back(std::ranges::count(copy, '\n'));
}

namespace {

// The mark after a macro call whose arguments left `lines`, or nothing: one
// that goes back no lines after a lambda.
auto after_macro(const macro_lines& lines) -> std::string {
    return lines.lambda && lines.back <= 0 ? " " + std::string{line_back_prefix} + "0 "
                                           : lines_back(lines.back);
}

// The mark after text that ends `lines` source lines before the text after
// it, or nothing.
auto lines_ahead(std::ptrdiff_t lines) -> std::string {
    return lines <= 0 ? std::string{}
                      : " " + std::string{line_ahead_prefix} + std::to_string(lines);
}

// The argument `,"{:spec}"` of `cpp2::to_string` for the format specification `spec`.
auto format_argument(std::string_view spec) -> std::string {
    auto result = std::string{",\"{:"};
    for (const auto value : spec) {
        if (value == '"' || value == '\\') result += '\\';
        result += value;
    }
    return result + "}\"";
}

auto is_literal_value(const std::vector<expression_token>& tokens, const expression& value,
                      const scope_model* scopes, scope_point point) -> bool;

class tree_renderer final {
public:
    explicit tree_renderer(const cpp1_expression_options& options,
                           const parsed_expression* source = nullptr)
        : options_{options}, source_{source} {}

    auto render_text(std::string_view text) -> std::string {
        const auto& experiments = options_.lowering().experiments;
        return render_parsed(parse_expression_text(text, experiments.enabled("try-operator"),
                                                   experiments.enabled("comprehension")));
    }

    auto render_condition(const expression_text& parsed, std::string_view name)
        -> std::vector<cpp1_condition_operand> {
        const auto* saved = use_tokens(&parsed.tokens);
        const auto& whole = parsed.root.children.front();
        const auto chain = whole.kind == expression_kind::binary &&
            token(whole.children.front().last) == "&&";
        auto operands = std::vector<const expression*>{};
        if (!chain) operands.push_back(&whole);
        for (const auto& operand : whole.children) {
            if (chain) operands.push_back(&operand);
        }
        auto result = std::vector<cpp1_condition_operand>{};
        const auto depth = bound_names_.size();
        for (const auto* operand : operands) {
            if (operand->kind != expression_kind::pattern_test) {
                result.push_back({{}, {}, render(*operand), {}, {}, operand->first});
                continue;
            }
            const auto parts = inspect_alternative_of(*tokens_, operand->children[1]);
            const auto subject = std::string{name} + std::to_string(result.size());
            auto roots = hold_roots(operand->children[0], subject);
            auto [test, bindings] = pattern_branch(parts, subject);
            while (!bindings.empty() && bindings.back() == ' ') bindings.pop_back();
            result.push_back({std::move(roots), render(operand->children[0]),
                              test.empty() ? "true" : test,
                              std::move(bindings), binding_guards(parts, subject),
                              operand->first});
            const auto names = bound_names(parts);
            bound_names_.insert(bound_names_.end(), names.begin(), names.end());
        }
        bound_names_.resize(depth);
        use_tokens(saved);
        return result;
    }

    auto render_let_else(const expression_text& parsed, std::string_view name)
        -> cpp1_condition_operand {
        const auto* saved = use_tokens(&parsed.tokens);
        const auto& cast = parsed.root.children.front();
        auto roots = hold_roots(cast.children[0], name);
        auto result = cpp1_condition_operand{std::move(roots), render(cast.children[0]),
            render_is(std::string{name}, cast.children[1]),
            "cpp2::impl::as<" +
                render_cpp1_expression_type(type_of(cast.children[1]), options_.context) + ">(" +
                std::string{name} + ")"};
        use_tokens(saved);
        return result;
    }

    // `parsed`, after declaring in `roots` the values it refers into; see
    // `hold_roots`.
    auto render_held(const expression_text& parsed, std::string_view name, std::string& roots)
        -> std::string {
        if (!parsed.tokens.empty()) {
            const auto* saved = use_tokens(&parsed.tokens);
            const auto& root = parsed.root.kind == expression_kind::sequence &&
                    parsed.root.children.size() == 1
                ? parsed.root.children.front() : parsed.root;
            roots += hold_roots(root, name);
            use_tokens(saved);
        }
        return render_parsed(parsed);
    }

    auto render_parsed(const expression_text& parsed) -> std::string {
        const auto* saved = use_tokens(&parsed.tokens);
        if (options_.discarded && !parsed.tokens.empty()) discarded_fold_ = comma_fold(parsed.root);
        auto result = parsed.tokens.empty() ? std::string{}
                                            : leading(0) + render(parsed.root);
        result += parsed.trailing;
        use_tokens(saved);
        return result;
    }

    auto render_items(const expression_text& parsed) -> std::vector<std::string> {
        const auto* list = whole_list(parsed);
        if (list == nullptr) return {render_parsed(parsed)};
        const auto* saved = use_tokens(&parsed.tokens);
        auto result = render_list_items(*list);
        use_tokens(saved);
        return result;
    }

    auto declared_receiver_type(const expression_text& parsed) -> const type_id* {
        if (parsed.tokens.empty()) return nullptr;
        const auto* saved = use_tokens(&parsed.tokens);
        const auto& root = parsed.root.kind == expression_kind::sequence &&
                parsed.root.children.size() == 1
            ? parsed.root.children.front() : parsed.root;
        const auto* result = receiver_type(root);
        use_tokens(saved);
        return result;
    }

    auto is_type_subject(const std::vector<expression_token>& tokens, const expression& node)
        -> bool {
        use_tokens(&tokens);
        return subject_type(node).has_value();
    }

private:
    const cpp1_expression_options& options_;
    // The text being rendered, when it knows where it is in the source.
    const parsed_expression* source_ = nullptr;
    const std::vector<cppfrontier::expression_token>* tokens_ = nullptr;
    // The interpolation being rendered, `tokens`, and where they are written.
    struct located_interpolation {
        const std::vector<cppfrontier::expression_token>* tokens = nullptr;
        const expression_text* located = nullptr;
    };
    located_interpolation interpolation_;
    // The run of adjacent string literals in `tokens_` that `string_text`
    // last rendered, and whether one of them interpolates.
    struct string_run {
        std::size_t first;
        std::size_t last;
        bool interpolates;
    };
    std::optional<string_run> string_run_;
    // The comma fold whose value is discarded, whose operands are each cast to
    // `void` as the comma discards them, so that none is an unused result.
    const expression* discarded_fold_ = nullptr;

    // The comma fold that `node` is, through grouping parentheses, or null.
    [[nodiscard]] auto comma_fold(const expression& node) const -> const expression* {
        const auto* value = &node;
        while ((value->kind == expression_kind::group || value->kind == expression_kind::sequence) &&
               value->children.size() == 1) {
            value = &value->children.front();
        }
        return value->kind == expression_kind::fold && folds_comma(*value) ? value : nullptr;
    }

    // Whether the fold `node` folds over the comma operator.
    [[nodiscard]] auto folds_comma(const expression& node) const -> bool {
        const auto& last = node.children.back();
        return last.first > node.op ? token(node.op + 1) == "," && node.op + 2 == last.first
                                    : token(last.last) == "," && last.last + 1 == node.op;
    }

    // Renders `tokens` from now on, and returns the tokens rendered before.
    // The name table's entry for the name, or with `qualifier` the qualifier,
    // that token `index` of the text begins, when the text knows its source position.
    [[nodiscard]] auto binding(std::size_t index, bool qualifier = false) const
        -> const name_resolution* {
        const auto* names = options_.lowering().names;
        if (names == nullptr || source_ == nullptr || tokens_ != &source_->tree().tokens) {
            return nullptr;
        }
        return names->at(source_->tree(), index, qualifier);
    }

    auto use_tokens(const std::vector<cppfrontier::expression_token>* tokens)
        -> const std::vector<cppfrontier::expression_token>* {
        string_run_.reset();
        return std::exchange(tokens_, tokens);
    }
    // The path of the text being rendered within the top-level text; see `last_use`.
    std::vector<std::size_t> path_;
    // Positive while rendering an operand that must stay an lvalue.
    int lvalue_operands_ = 0;
    // Positive while rendering a requires-expression, whose UFCS calls must
    // fail substitution rather than compilation.
    int requirements_ = 0;
    // The depth of template argument lists being rendered, where `int(bool)`
    // may be a function type.
    int template_arguments_ = 0;
    // Whether the check that `enabled` turns on applies: a requires-expression
    // is not evaluated, and a check there would make an invalid operation an
    // error rather than an unsatisfied requirement.
    [[nodiscard]] auto checks(bool enabled) const -> bool { return enabled && requirements_ == 0; }
    // Whether arithmetic is lowered to the `cpp2::checked_*` helpers: not in
    // a constant, where overflow is already an error.
    [[nodiscard]] auto checks_arithmetic() const -> bool {
        return checks(options_.lowering().checks.arithmetic) && !options_.constant && !options_.type_argument;
    }
    // Whether `node` ends in a pack expansion `xs...`, whose pattern is the
    // whole operation, as `1 + xs...` and `-xs...`, so it stays an operator.
    [[nodiscard]] auto expands(const expression& node) const -> bool {
        if (node.kind == expression_kind::postfix && token(node.op) == "...") return true;
        return (node.kind == expression_kind::binary || node.kind == expression_kind::prefix) &&
            !node.children.empty() && expands(node.children.back());
    }
    // Positive while rendering an unevaluated copy of an inspect alternative's
    // value, in which a nested inspect is a prvalue of its result type.
    int unevaluated_values_ = 0;
    // Positive while rendering the body of an inspect expression's lambda, a
    // block scope where a lambda may capture.
    int inspect_bodies_ = 0;
    // The hoisted name of each `?` rendered, by path and operator token, so
    // that rendering an operand again hoists nothing more.
    std::map<std::pair<std::vector<std::size_t>, std::size_t>, std::string> try_names_;
    // The hoisted name of each temporary that a `?` operand refers into.
    std::map<const expression*, std::string> try_roots_;
    // The names bound by the for-comprehension generators and inspect
    // alternatives enclosing the text being rendered.
    std::vector<std::string> bound_names_;
    // The token of the name being rendered when template arguments follow it,
    // which a base's qualifier names with `template`: `this->template f<1>`.
    std::size_t template_name_ = std::string::npos;

    // The capture-default of a lambda in the rendered text, none outside a function.
    [[nodiscard]] auto capture_default() const -> std::string {
        return options_.nonlocal && inspect_bodies_ == 0 ? "" : "&";
    }

    // The text that places the tokens being rendered in the source: the
    // source's own, or an interpolation's in one of its string literals.
    [[nodiscard]] auto located_tokens() const -> const expression_text* {
        if (source_ != nullptr && tokens_ == &source_->tree().tokens) return &source_->tree();
        return interpolation_.tokens == tokens_ ? interpolation_.located : nullptr;
    }

    // How token `index` is written when it stands for other source text, or null.
    [[nodiscard]] auto rewritten_at(std::size_t index) const -> const rewritten_token* {
        const auto* located = located_tokens();
        return located == nullptr ? nullptr : located->rewritten_at(index);
    }

    // The Cpp2 node of kind `kind` that tokens [first, last) are, when the
    // text knows where it is written.
    [[nodiscard]] auto node_of(std::size_t first, std::size_t last, node_kind kind) const
        -> std::optional<cpp2_ref> {
        const auto* located = located_tokens();
        if (located == nullptr) return std::nullopt;
        return expression_node(*located, first, last, kind);
    }

    // Token `index` as written in the source.
    [[nodiscard]] auto spelled(std::size_t index) const -> std::string_view {
        const auto& value = (*tokens_)[index];
        return value.spelling.empty() ? value.text : value.spelling;
    }

    // Whether `text` is tokens [first, last) as written, with the space
    // between them, and none stands for other source text.
    [[nodiscard]] auto copies_source(std::size_t first, std::size_t last,
                                     std::string_view text) const -> bool {
        for (auto index = first; index < last; ++index) {
            if (rewritten_at(index) != nullptr) return false;
            if (index != first) {
                const auto& space = (*tokens_)[index].leading;
                if (!text.starts_with(space)) return false;
                text.remove_prefix(space.size());
            }
            if (!text.starts_with(spelled(index))) return false;
            text.remove_prefix(spelled(index).size());
        }
        return text.empty();
    }

    [[nodiscard]] auto token(std::size_t index) const -> std::string_view {
        return index < tokens_->size() ? std::string_view{(*tokens_)[index].text}
                                       : std::string_view{};
    }

    [[nodiscard]] auto leading(std::size_t index) const -> std::string {
        const auto& value = (*tokens_)[index].leading;
        const auto blank = std::all_of(value.begin(), value.end(),
            [](char c) { return std::isspace(static_cast<unsigned char>(c)); });
        if (blank && (token(index) == "::" || (index > 0 && token(index - 1) == "::"))) return {};
        return value;
    }

    // The line breaks around the operator before operand `index` of `node`,
    // with the indentation after the last, for a rendering that moves the
    // operator: "" when there are none.
    [[nodiscard]] auto operator_line_breaks(const expression& node, std::size_t index) const
        -> std::string {
        return line_breaks(leading(node.children[index - 1].last) +
                           leading(node.children[index].first));
    }

    // The line breaks in `value`, with the indentation after the last.
    [[nodiscard]] static auto line_breaks(std::string_view value) -> std::string {
        const auto last = value.rfind('\n');
        if (last == std::string_view::npos) return {};
        return std::string(static_cast<std::size_t>(std::count(value.begin(), value.end(), '\n')),
                           '\n') + std::string{value.substr(last + 1)};
    }

    // The line breaks before the tokens [first, last), such as a closer and
    // a trailing comma, for a rendering that writes them itself or drops them.
    [[nodiscard]] auto line_breaks_before(std::size_t first, std::size_t last) const -> std::string {
        auto text = std::string{};
        for (auto index = first; index < last; ++index) text += leading(index);
        return line_breaks(text);
    }

    [[nodiscard]] auto wrapped(std::string_view name) const
        -> const cpp1_expression_options::wrapped_parameter* {
        return options_.wrapped_parameters.find(name);
    }

    [[nodiscard]] auto constructs(std::size_t index) const -> bool {
        return options_.constructions != nullptr && path_.empty() &&
            std::any_of(options_.constructions->begin(), options_.constructions->end(),
                [&](const construction& value) {
                    return value.position == index && value.name == token(index);
                });
    }

    // Whether token `index` is a whole argument that its call passes `out`
    // without `out` written.
    [[nodiscard]] auto passes_out(std::size_t index) const -> bool {
        if (options_.out_arguments == nullptr || source_ == nullptr ||
            tokens_ != &source_->tree().tokens) {
            return false;
        }
        const auto at = source_->position_of(index);
        return at && options_.out_arguments->contains({at->line, at->column});
    }

    // The definite last use at token `index`, unless the decision round keeps it unmoved.
    [[nodiscard]] auto last_use_at(std::size_t index) const -> const last_use* {
        if (options_.last_uses == nullptr || lvalue_operands_ > 0) return nullptr;
        for (const auto& use : *options_.last_uses) {
            if (use.path.size() == path_.size() + 1 && use.path.back() == index &&
                std::equal(path_.begin(), path_.end(), use.path.begin()) &&
                use.name == token(index)) {
                const auto* decided = options_.lowering().decided;
                const auto node = decided != nullptr && !decided->empty()
                    ? node_of(index, index + 1, node_kind::last_use) : std::nullopt;
                return node && decided->keep_unmoved(*node) && !use.inout_element ? nullptr : &use;
            }
        }
        return nullptr;
    }

    [[nodiscard]] auto is_string(std::size_t index) const -> bool {
        return index < tokens_->size() && (*tokens_)[index].kind == expression_token_kind::string;
    }

    [[nodiscard]] auto interpolates(std::size_t index) const -> bool {
        const auto& text = (*tokens_)[index].text;
        return !detail::scan_interpolations(text).parts.empty();
    }

    // Adjacent string literals are one operand: when one interpolates, the
    // first renders all their pieces as one `concat`; otherwise each is a
    // Cpp1 literal, `$R"(a)"` as `R"(a)"`.
    auto string_text(std::size_t index) -> std::string {
        if (!string_run_ || index < string_run_->first || index > string_run_->last) {
            auto run = string_run{index, index, false};
            while (run.first > 0 && is_string(run.first - 1)) --run.first;
            while (is_string(run.last + 1)) ++run.last;
            for (auto at = run.first; at <= run.last && !run.interpolates; ++at) {
                run.interpolates = interpolates(at);
            }
            string_run_ = run;
        }
        const auto run = *string_run_;
        const auto [first, last, any] = run;
        if (!any) {
            const auto& text = (*tokens_)[index].text;
            return text.starts_with('$') ? text.substr(1) : text;
        }
        if (index != first) return {};
        auto pieces = std::vector<std::string>{};
        for (auto at = first; at <= last; ++at) {
            // Where each interpolation is written, when the literal knows.
            const auto* text = located_tokens();
            const auto located = text != nullptr && text->begin
                ? interpolated_texts(*text, at) : std::vector<expression_text>{};
            path_.push_back(at);
            add_string_pieces((*tokens_)[at].text, pieces, located.empty() ? nullptr : &located);
            path_.pop_back();
        }
        // Rendering an interpolation renders other tokens.
        string_run_ = run;
        return join_interpolation(pieces);
    }

    // Token `index`, tagged with its Cpp2 token, and the token's own text
    // in it, if it copies that.
    auto token_text(std::size_t index) -> std::string {
        const auto& value = (*tokens_)[index];
        // A capture's name stands for the capture `x$`.
        const auto capture = value.kind == expression_token_kind::identifier &&
            rewritten_at(index) != nullptr &&
            !is_function_expression_name(value.text);
        auto node = node_of(index, index + 1,
            capture ? node_kind::capture
            : value.kind == expression_token_kind::identifier ? node_kind::name
            : value.kind == expression_token_kind::punctuation ? node_kind::operator_
            : node_kind::expression);
        // A token standing for other source text, such as a capture's, is an idiom's.
        if (node && rewritten_at(index) == nullptr &&
            !lowering_detail::written_at(node->span, spelled(index))) {
            node.reset();
            // The name of a capture `(e)$` after `is` or `as`, which keeps its parentheses.
            const auto open = index > 0 && token(index - 1) == "(" && token(index + 1) == ")"
                ? located_tokens()->position_of(index - 1) : std::nullopt;
            if (const auto span = open ? lowering_detail::parenthesized_capture(*open) : std::nullopt) {
                node = cpp2_ref{0, *span, node_kind::capture};
            }
        }
        // A last use is tagged around the name it moves or forwards.
        const auto* use = node && value.kind == expression_token_kind::identifier &&
                !passes_out(index) && !(index > 0 && token(index - 1) == ".")
            ? last_use_at(index) : nullptr;
        auto outer = lowering_detail::tag_scope{use != nullptr
            ? std::optional{cpp2_ref{node->file, node->span, node_kind::last_use}} : std::nullopt};
        auto scope = lowering_detail::tag_scope{node};
        auto text = use != nullptr ? identifier_text(index) : render_token(index);
        if (use != nullptr) {
            text = copies_source(index, index + 1, text)
                ? scope.close(std::move(text), piece_role::verbatim) : scope.close(std::move(text));
            return outer.close(last_use_text(*use, std::move(text)));
        }
        if (!node) return text;
        if (copies_source(index, index + 1, text)) {
            return scope.close(std::move(text), piece_role::verbatim);
        }
        if (rewritten_at(index) == nullptr) {
            lowering_detail::tag_scope{node}.close(std::string{spelled(index)},
                                                   piece_role::verbatim);
        }
        return scope.close(std::move(text));
    }

    auto render_token(std::size_t index) -> std::string {
        const auto& value = (*tokens_)[index];
        if (value.kind == expression_token_kind::string) return string_text(index);
        if (value.kind != expression_token_kind::identifier) return value.text;
        auto text = identifier_text(index);
        if (passes_out(index)) return "cpp2::impl::out(&" + text + ")";
        // A member name's last use applies only to a UFCS call; see `render_ufcs`.
        if (const auto* use = index > 0 && token(index - 1) == "." ? nullptr : last_use_at(index)) {
            return last_use_text(*use, std::move(text));
        }
        return text;
    }

    // A last use that holders may refer to calls the runtime's
    // `cpp2::impl::last_use`, which moves when they own their data.
    [[nodiscard]] auto last_use_text(const last_use& use, std::string text) const -> std::string {
        if (use.inout_element) {
            return "cpp2::impl::inout_element<decltype(" + cpp1_identifier(use.name) + ")>(" + text + ")";
        }
        if (!use.holders.empty() && use.kind != last_use_kind::this_member) {
            const auto known = options_.lowering().experiments.enabled("owning-last-use");
            auto holders = std::string{};
            for (const auto& through : use.holders) {
                auto types = std::string{};
                for (const auto& holder : through) {
                    auto type = "decltype(" + cpp1_identifier(holder.name) + ")";
                    if (holder.parameter) type = "std::remove_reference_t<" + type + ">";
                    if (holder.taken_over) type = "cpp2::impl::taken_over<" + type + ">";
                    types += (types.empty() ? "" : ", ") + type;
                }
                if (through.size() > 1) types = "cpp2::impl::any_owner<" + types + ">";
                if (known) types = "cpp2::impl::known_owner<" + types + ">";
                holders += (holders.empty() ? "" : ", ") + types;
            }
            if (use.move_argument || use.move_only_argument) {
                return std::string{use.move_argument ? "cpp2::impl::last_use_argument<"
                                                     : "cpp2::impl::last_use_move_only<"} +
                    holders + ">(" + text + ")";
            }
            if (use.kind == last_use_kind::forward) {
                return "cpp2::impl::last_use_forward<decltype(" + cpp1_identifier(use.name) +
                    "), " + holders + ">(" + text + ")";
            }
            return "cpp2::impl::last_use<" + holders + ">(" + text + ")";
        }
        switch (use.kind) {
        case last_use_kind::move: return "cpp2::move(" + text + ")";
        case last_use_kind::forward: return "CPP2_FORWARD(" + text + ")";
        // A dependent base's member is named through the moved object.
        case last_use_kind::this_member:
            return "cpp2::move(*this)." + (text.starts_with("this->") ? text.substr(6) : text);
        }
        return text;
    }

    // Whether identifier `index`, with the `A::` qualifiers before it, names a
    // lazy object (experiment `lazy`).
    auto names_lazy_object(std::size_t index) -> bool {
        const auto& value = (*tokens_)[index];
        const auto named = [&](const auto& object) { return object.name == value.text; };
        if (options_.lowering().lazy_objects == nullptr) return false;
        const auto& objects = *options_.lowering().lazy_objects;
        if (std::none_of(objects.begin(), objects.end(), named)) return false;
        if (options_.scopes == nullptr || !options_.point.valid()) return true;
        // A qualifier's template arguments, as in `box<int>::table`, are
        // skipped, with the `<` and `>` inside brackets in them.
        auto qualified = value.text;
        for (auto at = index; at >= 2 && token(at - 1) == "::";) {
            auto before = at - 2;
            for (auto angles = 0, brackets = 0;
                 before > 0 && (angles > 0 || detail::angle_closes(token(before)) > 0);) {
                const auto text = token(before);
                if (detail::is_close_bracket(text)) ++brackets;
                else if (detail::is_open_bracket(text)) --brackets;
                else if (brackets == 0) {
                    angles += text == "<" ? -1 : static_cast<int>(detail::angle_closes(text));
                }
                --before;
                if (angles == 0) break;
            }
            if ((*tokens_)[before].kind != expression_token_kind::identifier) break;
            qualified = (*tokens_)[before].text + "::" + qualified;
            at = before;
        }
        // Also through a using-declaration.
        const auto* found = options_.scopes->lookup(qualified, options_.point);
        if (found != nullptr) found = options_.scopes->resolve(*found);
        return found != nullptr && std::any_of(objects.begin(), objects.end(),
            [&](const auto& object) { return named(object) && object.symbol == found->symbol; });
    }

    // The qualifier of an unqualified `name` that lookup finds as a data
    // member or function of a base of the enclosing type, or of a type
    // enclosing it, or does not find or finds outside that type while a base
    // declares it, in a template, since Cpp1 does not look into a dependent
    // base: `this->`, or the base's name for a static member, which may be in
    // a constant expression, and where there is no `this` or it cannot be
    // used, as in a default argument or a `requires` clause.
    [[nodiscard]] auto base_member_qualifier(std::string_view name) const -> std::string {
        if (options_.scopes == nullptr || !options_.point.valid()) return {};
        const auto& scopes = *options_.scopes;
        const auto* found = scopes.lookup(name, options_.point);
        const auto* innermost = scopes.enclosing_type(options_.point);
        for (const auto* type = innermost; type != nullptr;
             type = scopes.enclosing_type(type->point())) {
            if (found != nullptr && found != scopes.lookup(name, type->point()) &&
                (found != scopes.member(*type, name) || scopes.declared_in(*found, *type))) {
                return {};
            }
            if (type->bases.empty()) continue;
            auto in_template = false;
            for (const auto* outer = type; outer != nullptr && !in_template;
                 outer = scopes.enclosing_type(outer->point())) {
                in_template = outer->is_template;
            }
            if (!in_template) return {};
            for (const auto& base : type->bases) {
                const auto* member = scopes.base_member(base, name, type->point());
                if (member == nullptr) continue;
                const auto non_static = member->kind == scope_model::entry_kind::object
                    ? !member->is_static_or_alias : scopes.overload_has_this(*member);
                if (non_static && type != innermost) return {};
                return non_static && scopes.lookup("this", options_.point) != nullptr &&
                        !options_.nonlocal && !options_.constant
                    ? std::string{"this->"}
                    : render_cpp1_expression_type(base, options_.context) + "::";
            }
        }
        return {};
    }

    auto identifier_text(std::size_t index) -> std::string {
        const auto& value = (*tokens_)[index];
        // `__identifier__name` is a name that no keyword rule applies to.
        const auto keyword = keyword_text(value) == value.text;
        const auto previous = index > 0 ? token(index - 1) : std::string_view{};
        const auto next = token(index + 1);
        const auto member = previous == "." || previous == ".." || previous == "->";
        if (value.type_marker) return "typename";
        if (keyword && value.text == "this" && !member) {
            const auto object = options_.lowering().this_object;
            return object.empty() || next == "." ? "(*this)" : std::string{object};
        }
        // A name bound by an enclosing for-comprehension is the lambda's parameter.
        if (!member && previous != "::" && std::find(bound_names_.begin(), bound_names_.end(),
                                                     value.text) != bound_names_.end()) {
            return cpp1_identifier(value.text);
        }
        if (!member && names_lazy_object(index)) return cpp1_identifier(value.text) + ".value()";
        if (!member && previous != "::" && wrapped(value.text) && previous != "out" &&
            next != "=") {
            return cpp1_identifier(value.text) + ".value()";
        }
        if (keyword && !member && previous != "::" && next != "::" && is_support_name(value.text)) {
            return "cpp2::" + value.text;
        }
        // A fundamental alias in an expression is the runtime's alias, which
        // is one name, so `u8(5)` and `u8{5}` are functional casts.
        if (keyword && !member && previous != "::" && is_fundamental_type_keyword(value.text)) {
            return "cpp2::" + value.text;
        }
        // Unqualified `type_of(x)` is `CPP2_TYPEOF(x)`, as in a type.
        if (keyword && !member && previous != "::" && value.text == "type_of" && next == "(") {
            return "CPP2_TYPEOF";
        }
        if (!member && previous != "::" && next != "::") {
            auto qualifier = base_member_qualifier(value.text);
            if (!qualifier.empty() && index == template_name_) qualifier += "template ";
            if (qualifier.empty() && options_.scopes != nullptr && options_.point.valid()) {
                if (const auto* base =
                        dependent_base_declaring(*options_.scopes, options_.point, value.text)) {
                    qualifier = "typename " +
                        render_cpp1_expression_type(*base, options_.context) + "::" +
                        (next == "<" ? "template " : "");
                }
            }
            return qualifier + cpp1_identifier(value.text);
        }
        return cpp1_identifier(value.text);
    }

    // Adds the raw pieces of `$R"d(text (expr)$ text)d"` and
    // `cpp2::to_string(expr)` (or `cpp2::to_string(expr,"{:spec}")` for
    // `(expr:spec)$`) to `pieces`, omitting empty raw pieces.
    auto add_raw_interpolation_pieces(std::string_view text, std::vector<std::string>& pieces,
                                      const std::vector<expression_text>* located) -> void {
        const auto open = text.find('(');
        const auto close = text.rfind(')');
        if (open == std::string_view::npos || close == std::string_view::npos || close < open) {
            pieces.emplace_back(text.substr(1));
            return;
        }
        const auto delimiter = text.substr(3, open - 3);
        const auto added = pieces.size();
        const auto add_raw = [&](std::string_view piece) {
            if (!piece.empty()) {
                pieces.push_back("R\"" + std::string{delimiter} + "(" + std::string{piece} + ")" +
                                 std::string{delimiter} + "\"");
            }
        };
        auto chunk_begin = open + 1;
        auto ordinal = std::size_t{0};
        for (const auto& [start, end] : detail::scan_interpolations(text).parts) {
            add_raw(text.substr(chunk_begin, start - chunk_begin));
            const auto [expression, format] =
                detail::split_interpolation(text.substr(start + 1, end - start - 1));
            path_.push_back(ordinal++);
            auto piece = "cpp2::to_string(" + render_interpolation(expression, located, ordinal - 1);
            path_.pop_back();
            if (format) piece += format_argument(*format);
            pieces.push_back(piece + ")");
            chunk_begin = end + 2;
        }
        add_raw(text.substr(chunk_begin, close - chunk_begin));
        if (pieces.size() == added) {
            pieces.push_back("R\"" + std::string{delimiter} + "()" + std::string{delimiter} + "\"");
        }
    }

    // Interpolation `ordinal` of a string literal, `expression`, tagged with
    // the Cpp2 nodes in it when `located` places it in the source.
    auto render_interpolation(std::string_view expression,
                              const std::vector<expression_text>* located, std::size_t ordinal)
        -> std::string {
        const auto& experiments = options_.lowering().experiments;
        const auto parsed = parse_expression_text(without_comments(expression),
                                                  experiments.enabled("try-operator"),
                                                  experiments.enabled("comprehension"));
        const auto* place = located != nullptr && ordinal < located->size()
            ? &(*located)[ordinal] : nullptr;
        const auto same = place != nullptr && std::equal(parsed.tokens.begin(), parsed.tokens.end(),
            place->tokens.begin(), place->tokens.end(),
            [](const expression_token& left, const expression_token& right) {
                return left.text == right.text;
            });
        const auto saved = interpolation_;
        if (same) interpolation_ = {&parsed.tokens, place};
        auto result = render_parsed(parsed);
        interpolation_ = saved;
        return result;
    }

    // The pieces of an interpolated literal, joined by one braced list so they
    // are evaluated left to right.
    static auto join_interpolation(const std::vector<std::string>& pieces) -> std::string {
        if (pieces.size() == 1) return pieces.front();
        auto result = std::string{"cpp2::impl::concat({"};
        for (const auto& piece : pieces) {
            if (&piece != &pieces.front()) result += ", ";
            result += piece;
        }
        return result + "})";
    }

    // Adds the pieces of the string literal `text` to `pieces`: the literal
    // itself, or the text around its interpolations and their values.
    auto add_string_pieces(std::string_view text, std::vector<std::string>& pieces,
                           const std::vector<expression_text>* located) -> void {
        if (text.starts_with("$R\"")) return add_raw_interpolation_pieces(text, pieces, located);
        const auto quote = text.find('"');
        if (quote == std::string_view::npos || (quote > 0 && text[quote - 1] == 'R')) {
            pieces.emplace_back(text);
            return;
        }
        const auto parts = detail::scan_interpolations(text).parts;
        if (parts.empty()) {
            pieces.emplace_back(text);
            return;
        }
        auto chunk_begin = quote + 1;
        auto ordinal = std::size_t{0};
        for (const auto& [open, close] : parts) {
            if (open != chunk_begin) {
                pieces.push_back("\"" + std::string{text.substr(chunk_begin, open - chunk_begin)} +
                                 "\"");
            }
            const auto chunk = unescape_interpolation(text, open + 1, close);
            const auto [expression, format] = detail::split_interpolation(chunk);
            path_.push_back(ordinal++);
            auto piece = "cpp2::to_string(" + render_interpolation(expression, located, ordinal - 1);
            path_.pop_back();
            if (format) piece += format_argument(*format);
            pieces.push_back(piece + ")");
            chunk_begin = close + 2;
        }
        if (chunk_begin != text.size() - 1) {
            pieces.push_back("\"" +
                             std::string{text.substr(chunk_begin, text.size() - 1 - chunk_begin)} +
                             "\"");
        }
    }

    [[nodiscard]] auto raw(const expression& node) const -> std::string {
        auto result = std::string{};
        for (auto index = node.first; index < node.last; ++index) {
            if (index != node.first) result += (*tokens_)[index].leading;
            result += (*tokens_)[index].text;
        }
        return result;
    }

    auto render_children(const expression& node) -> std::vector<std::string> {
        auto result = std::vector<std::string>{};
        result.reserve(node.children.size());
        for (const auto& child : node.children) result.push_back(render(child));
        return result;
    }

    // The rendered children with `front` as the first one's text, so that
    // each child is rendered once.
    auto render_children(const expression& node, std::string front) -> std::vector<std::string> {
        auto result = std::vector<std::string>{};
        result.reserve(node.children.size());
        result.push_back(std::move(front));
        for (auto index = std::size_t{1}; index < node.children.size(); ++index) {
            result.push_back(render(node.children[index]));
        }
        return result;
    }

    // The tokens of [first, last) with `children` substituted by `texts`.
    // `templated` lists the tokens that take a `template` keyword before them.
    auto splice(std::size_t first, std::size_t last, const std::vector<expression>& children,
                const std::vector<std::string>& texts,
                const std::vector<std::size_t>& templated = {}) -> std::string {
        auto result = std::string{};
        // A space keeps two pieces from joining into another token, as `-` and
        // `--b` into `---b`, which Cpp1 reads as `-- -b`, `%` and `::k` into
        // the digraph `%:`, or `0x1e` and `+2` into one pp-number.
        const auto append = [&](std::string_view piece) {
            if (!result.empty() && !piece.empty()) {
                const auto left = result.back();
                const auto right = piece.front();
                if ((left == right && (left == '+' || left == '-' || left == '&')) ||
                    (left == '/' && (right == '*' || right == '/')) ||
                    (left == '%' && right == ':') ||
                    ((right == '+' || right == '-') &&
                     std::string_view{"eEpP"}.find(left) != std::string_view::npos &&
                     ends_with_number(result))) {
                    result += ' ';
                }
            }
            result += piece;
        };
        auto child = std::size_t{0};
        for (auto index = first; index < last;) {
            while (child < children.size() && children[child].last <= index) ++child;
            if (child < children.size() && children[child].first == index) {
                if (index != first) result += leading(index);
                append(texts[child]);
                index = children[child].last;
                ++child;
            }
            else {
                // A string literal that the run before it renders is empty.
                auto text = token_text(index);
                if (index != first && !(text.empty() && is_string(index))) result += leading(index);
                if (std::ranges::find(templated, index) != templated.end()) result += "template ";
                append(text);
                ++index;
            }
        }
        return result;
    }

    auto verbatim(const expression& node, const std::vector<std::string>& texts) -> std::string {
        return splice(node.first, node.last, node.children, texts);
    }

    auto verbatim(const expression& node) -> std::string {
        return verbatim(node, render_children(node));
    }

    // Cpp2 postfix `*`, `&`, `~`, `++` and `--` render as Cpp1 prefix
    // operators, which need parentheses before further postfix operators.
    auto receiver(const expression& node) -> std::string {
        auto text = render(node);
        if (node.kind == expression_kind::postfix &&
            (token(node.op) == "*" || token(node.op) == "&" || token(node.op) == "~" ||
             token(node.op) == "++" || token(node.op) == "--")) {
            return "(" + text + ")";
        }
        return text;
    }

    // The values that `operand` refers into through member accesses,
    // subscripts, member calls, postfix operators, `as` casts and `move` and
    // `forward`, innermost first: each call and cast on that path, and the
    // value it begins with unless that is a name or a `?`, as `mk()` and
    // `mk().vals()` in `mk().vals()[0]`. `operand` itself is not one.
    auto try_roots(const expression& operand) const -> std::vector<const expression*> {
        auto roots = std::vector<const expression*>{};
        const auto* node = &operand;
        while (true) {
            if (node != &operand &&
                (node->kind == expression_kind::call || node->kind == expression_kind::is_as)) {
                roots.push_back(node);
            }
            const auto* next = node->kind == expression_kind::member ||
                    node->kind == expression_kind::subscript ||
                    (node->kind == expression_kind::is_as && token(node->op) == "as") ||
                    (node->kind == expression_kind::group && node->children.size() == 1) ||
                    (node->kind == expression_kind::argument && token(node->op) != "out") ||
                    (node->kind == expression_kind::postfix && token(node->op) != "?")
                ? &node->children.front()
                : node->kind == expression_kind::call &&
                    node->children.front().kind == expression_kind::member
                ? &node->children.front().children.front() : nullptr;
            if (next == nullptr) break;
            node = next;
        }
        if (node != &operand && (roots.empty() || roots.back() != node) &&
            node->kind != expression_kind::name &&
            !(node->kind == expression_kind::postfix && token(node->op) == "?")) {
            roots.push_back(node);
        }
        std::ranges::reverse(roots);
        return roots;
    }

    // The declarations `auto&& name_root_k = value;` of the values that
    // `operand` refers into (`try_roots`), which `operand` is rendered
    // through from now on, so that a reference bound to it does not outlive
    // them.
    auto hold_roots(const expression& operand, std::string_view name) -> std::string {
        auto result = std::string{};
        auto count = 0;
        for (const auto* root : try_roots(operand)) {
            const auto held = std::string{name} + "_root_" + std::to_string(count++);
            result += "auto&& " + held + " = " + render(*root) + "; ";
            try_roots_[root] = "CPP2_FORWARD(" + held + ")";
        }
        return result;
    }

    // `e?` hoists `auto&& name = cpp2::try_hold(e); if (!name) { return
    // cpp2::try_failure(name); }` before the statement, after the hoists of any
    // `?` within `e`, and reads as `*name` forwarded. `try_hold` keeps an
    // lvalue a reference and moves an rvalue into a temporary that the
    // reference extends. Each value that `e` refers into (`try_roots`), as
    // `mk()` in `mk()[0]?`, is hoisted first, as `auto&& root = mk();`, so
    // that it lives as long as the reference.
    auto render_try(const expression& node) -> std::string {
        auto& name = try_names_[{path_, node.op}];
        if (name.empty()) {
            auto& hoists = *options_.try_hoists;
            // The text hoisted is tagged with what it is made for, as Clang's
            // errors about it are reported there.
            const auto hoist = [&](const expression& made_for, const auto& make) {
                auto scope = lowering_detail::tag_scope{
                    node_of(made_for.first, made_for.last, node_kind::expression)};
                hoists.statements.append(scope.close(lowering_detail::line_text{make()}));
            };
            for (const auto* root : try_roots(node.children.front())) {
                hoist(*root, [&] {
                    const auto value = render(*root);
                    const auto held = std::string{generated_name_prefix} + "try_" +
                        std::to_string(hoists.count++);
                    try_roots_[root] = "CPP2_FORWARD(" + held + ")";
                    return "auto&& " + held + " = " + value + "; ";
                });
            }
            hoist(node, [&] {
                const auto operand = render(node.children.front());
                name = std::string{generated_name_prefix} + "try_" + std::to_string(hoists.count++);
                return "auto&& " + name + " = cpp2::try_hold(" + operand + "); if (!" + name + ") { " +
                    std::string{options_.errors_skip_postconditions ? skip_postconditions : ""} +
                    "return cpp2::try_failure(CPP2_FORWARD(" + name + ")); } ";
            });
        }
        return "(*CPP2_FORWARD(" + name + "))";
    }

    auto postfix_chain(const expression& node) -> std::string {
        return verbatim(node, render_children(node, receiver(node.children.front())));
    }

    // The template arguments of `new<T>`, without whitespace.
    // Without spaces, except one between two words, as in `const int`.
    auto compact_template_arguments(const expression& name) -> std::string {
        const auto word = [](char value) {
            return std::isalnum(static_cast<unsigned char>(value)) || value == '_';
        };
        auto result = std::string{};
        auto space = false;
        for (const auto value : splice(name.first + 2, name.last - 1, name.children,
                                       name_texts(name))) {
            if (std::isspace(static_cast<unsigned char>(value))) {
                space = true;
                continue;
            }
            if (space && !result.empty() && word(result.back()) && word(value)) result += ' ';
            space = false;
            result += value;
        }
        return result;
    }

    // Whether the name `node` has a template argument list after token `from`,
    // as in `N::f<T>`.
    [[nodiscard]] auto has_template_arguments(const expression& node,
                                              std::size_t from = 0) const -> bool {
        for (auto index = std::max(from, node.first) + 1; index < node.last; ++index) {
            if (token(index) != "<") continue;
            if ((*tokens_)[index - 1].kind == expression_token_kind::identifier &&
                token(index - 1) != "operator") {
                return true;
            }
            // `operator+<T>`, `operator()<T>` and `operator[]<T>`.
            if (index >= node.first + 2 && token(index - 2) == "operator") return true;
            if (index >= node.first + 3 && token(index - 3) == "operator" &&
                (token(index - 1) == ")" || token(index - 1) == "]")) {
                return true;
            }
        }
        return false;
    }

    // The `::` before the last component of the qualified name `node`.
    [[nodiscard]] auto last_separator(const expression& node) const -> std::optional<std::size_t> {
        auto result = std::optional<std::size_t>{};
        auto child = node.children.begin();
        for (auto index = node.first + 1; index < node.last; ++index) {
            if (child != node.children.end() && index == child->first) {
                index = child++->last - 1;
            }
            else if (token(index) == "::") {
                result = index;
            }
        }
        return result;
    }

    // An integer or character literal, or a constant of a fundamental type
    // declared with `==` or a value template parameter, which `as` checks at
    // compile time.
    [[nodiscard]] auto is_as_literal(const expression& node) const -> bool {
        // `(-1)` is its one element.
        if (node.kind == expression_kind::group && node.children.size() == 1) {
            return is_as_literal(node.children.front());
        }
        if (node.kind == expression_kind::name && options_.scopes != nullptr &&
            options_.point.valid()) {
            const auto* found = options_.scopes->lookup(raw(node), options_.point);
            if (found != nullptr) found = options_.scopes->resolve(*found);
            if (found != nullptr && found->is_constant &&
                found->type.kind == type_kind::fundamental) {
                return true;
            }
        }
        auto index = node.first;
        if (node.kind == expression_kind::prefix && node.last == node.first + 2 &&
            (token(index) == "-" || token(index) == "+")) {
            ++index;
        }
        else if (node.last != node.first + 1) {
            return false;
        }
        const auto& value = (*tokens_)[index];
        if (value.kind == expression_token_kind::character) return true;
        if (value.kind != expression_token_kind::number) return false;
        return is_integer_literal_token(value.text);
    }

    // The member templates of a dependent scope in a qualified name, which take
    // `template`: `base<T>::f<int>` is `base<T>::template f<int>`.
    [[nodiscard]] auto dependent_member_templates(const expression& node) const
        -> std::vector<std::size_t> {
        auto result = std::vector<std::size_t>{};
        if (options_.scopes == nullptr && options_.dependent_names.empty() &&
            options_.lowering().names == nullptr) {
            return result;
        }
        auto dependent = false;
        for (auto index = node.first; index + 2 < node.last; ++index) {
            const auto& value = (*tokens_)[index];
            dependent = dependent || value.text == "decltype" || names_dependent_scope(index);
            if (dependent && value.text == "::" &&
                (*tokens_)[index + 1].kind == expression_token_kind::identifier &&
                token(index + 2) == "<") {
                result.push_back(index + 1);
            }
        }
        return result;
    }

    // What the name at token `index` binds to in the name table, where the
    // text knows its source position: the qualifier that ends there, as `T`
    // of `T::x`, else the name; nothing when the table has no name there.
    [[nodiscard]] auto bound_entry(std::size_t index) const
        -> std::optional<const scope_model::entry*> {
        if (const auto* qualifier = binding(index, true)) return qualifier->found;
        if (const auto* name = binding(index); name != nullptr && name->name == token(index)) {
            return name->found;
        }
        return std::nullopt;
    }

    // Whether the name at token `index` is a dependent scope
    // (`is_dependent_entry`): by its binding, where the text has one, else by
    // lookup at `point` or as one of `dependent_names`. A later part of a
    // qualified name is not one itself; its scope is.
    [[nodiscard]] auto names_dependent_scope(std::size_t index) const -> bool {
        const auto& value = (*tokens_)[index];
        if (value.kind != expression_token_kind::identifier) return false;
        if (const auto bound = bound_entry(index)) {
            return !(index != 0 && token(index - 1) == "::") &&
                is_dependent_entry(*bound, options_.lowering().names->scopes());
        }
        return std::ranges::find(options_.dependent_names, value.text) !=
                options_.dependent_names.end() ||
            (options_.scopes != nullptr &&
             is_dependent_entry(options_.scopes->lookup(value.text, options_.point),
                                *options_.scopes));
    }

    // The names of tokens `first` to `last` that are dependent scopes, which
    // a type parsed from them marks; see `mark_dependent_names`.
    [[nodiscard]] auto dependent_names_in(std::size_t first, std::size_t last) const
        -> std::vector<std::string> {
        auto result = std::vector<std::string>{};
        for (auto index = first; index < last && index < tokens_->size(); ++index) {
            if (names_dependent_scope(index)) result.push_back((*tokens_)[index].text);
        }
        return result;
    }

    // What the qualified name `node` binds to, where the text has its binding:
    // that of its last component, as `deep` of `nest<T>::deep<int>`, or of the
    // whole name, as `nest::deep`.
    [[nodiscard]] auto bound_name(const expression& node) const
        -> std::optional<const scope_model::entry*> {
        auto last = node.first;
        auto plain = std::string{};
        auto depth = 0;
        for (auto index = node.first; index < node.last; ++index) {
            const auto text = token(index);
            if (text == "<") ++depth;
            else if (text == ">") --depth;
            else if (text == ">>") depth -= 2;
            else if (depth == 0 && (*tokens_)[index].kind == expression_token_kind::identifier) {
                last = index;
            }
            if (depth == 0 && text != ">" && text != ">>") plain += text;
        }
        if (const auto* name = binding(last); name != nullptr && name->name == token(last)) {
            return name->found;
        }
        if (const auto* name = binding(node.first); name != nullptr && name->name == plain) {
            return name->found;
        }
        return std::nullopt;
    }

    // A qualified name that lookup finds to be a type of a dependent scope, as
    // `inner::deep` for a type `inner` nested in a class template.
    [[nodiscard]] auto names_dependent_type(const expression& node) const -> bool {
        const auto name = raw(node);
        if (name.find("::") == std::string::npos) return false;
        const auto* found = static_cast<const scope_model::entry*>(nullptr);
        if (const auto bound = bound_name(node)) {
            if (*bound != nullptr) found = options_.lowering().names->scopes().resolve(**bound);
        } else if (options_.scopes != nullptr && options_.point.valid()) {
            found = options_.scopes->lookup(name, options_.point);
            if (found != nullptr) found = options_.scopes->resolve(*found);
        }
        return found != nullptr && found->kind == scope_model::entry_kind::type &&
            type_of(node).is_dependent;
    }

    // An associated type, `I::Item`, or a member of one, `I::Item::x`, or a
    // function that a trait declares for a type, `I::make`.
    [[nodiscard]] auto names_trait_member(const expression& node) const -> bool {
        return node.first + 2 < node.last && options_.scopes != nullptr && options_.scopes->has_traits() &&
            options_.point.valid() &&
            cppfrontier::names_trait_member(parse_type(raw(node)), *options_.scopes, options_.point);
    }

    auto render_name(const expression& node) -> std::string {
        // A name marked `type` is a type: `type T::y<int>` is `typename T::template y<int>`,
        // as is one that names a type of a dependent scope.
        if ((*tokens_)[node.first].type_marker || names_dependent_type(node)) {
            return render_cpp1_expression_type(type_of(node), options_.context);
        }
        if (names_trait_member(node)) {
            auto type = type_of(node);
            type.is_dependent = false;
            return render_cpp1_expression_type(type, options_.context);
        }
        const auto saved = template_name_;
        template_name_ = node.first + 1 < node.last && token(node.first + 1) == "<"
            ? node.first : std::string::npos;
        auto result = splice(node.first, node.last, node.children, name_texts(node),
                             dependent_member_templates(node));
        template_name_ = saved;
        return result;
    }

    // The Cpp2 template whose template argument list is `list`, a child of
    // the name `node`, where the text has its binding, or null.
    [[nodiscard]] auto argument_template(const expression& node, const expression& list) const
        -> const scope_model::entry* {
        const auto* names = options_.lowering().names;
        if (names == nullptr || list.first < node.first + 2) return nullptr;
        const auto& scopes = names->scopes();
        const auto at = list.first - 2;
        const auto* found = static_cast<const scope_model::entry*>(nullptr);
        const auto* name = binding(at);
        if (name == nullptr || name->name != token(at)) name = binding(at, true);
        if (name != nullptr && name->name == token(at)) {
            found = name->target != nullptr ? name->target : name->found;
        }
        // `h` of `N::h<pt()>::f`, a member of the qualifier `N`.
        else if (const auto* qualifier = at >= node.first + 2 && token(at - 1) == "::"
                     ? binding(at - 2, true) : nullptr;
                 qualifier != nullptr && qualifier->found != nullptr) {
            const auto* owner = scopes.resolve(
                qualifier->target != nullptr ? *qualifier->target : *qualifier->found);
            if (owner != nullptr) found = scopes.member(*owner, token(at));
        }
        if (found != nullptr) found = scopes.resolve(*found);
        return found != nullptr && !found->template_parameters.empty() ? found : nullptr;
    }

    // The rendered template argument lists of a name. Template arguments
    // spelled with a leading `*`, `const` or `type`, and function types, are types.
    auto name_texts(const expression& node) -> std::vector<std::string> {
        ++template_arguments_;
        auto texts = render_children(node);
        --template_arguments_;
        for (std::size_t index = 0; index < node.children.size(); ++index) {
            const auto& child = node.children[index];
            auto arguments = std::vector<std::pair<std::size_t, std::size_t>>{};
            auto begin = child.first;
            auto depth = 0;
            for (auto position = child.first; position < child.last; ++position) {
                const auto value = token(position);
                if (value == "(" || value == "[" || value == "{" || value == "<") ++depth;
                else if (value == ")" || value == "]" || value == "}" || value == ">") --depth;
                else if (value == "," && depth == 0) {
                    arguments.emplace_back(begin, position);
                    begin = position + 1;
                }
            }
            arguments.emplace_back(begin, child.last);
            // A function type `(x: int) -> int`: a parenthesized list followed
            // by `->`, `throws` or `noexcept`, which no expression is.
            const auto is_function_type = [&](const auto& argument) {
                if (token(argument.first) != "(") return false;
                auto nesting = 0;
                for (auto position = argument.first; position < argument.second; ++position) {
                    const auto value = token(position);
                    if (value == "(" || value == "[" || value == "{") ++nesting;
                    else if ((value == ")" || value == "]" || value == "}") && --nesting == 0) {
                        return position + 1 < argument.second &&
                            (token(position + 1) == "->" || detail::is_exception_specifier(token(position + 1)));
                    }
                }
                return false;
            };
            const auto is_type = [&](const auto& argument) {
                return argument.first < argument.second &&
                    (token(argument.first) == "*" || token(argument.first) == "const" ||
                     marks_type_id(*tokens_, argument.first, argument.second,
                                   type_options().type_operators) ||
                     is_function_type(argument));
            };
            // A value argument of a Cpp2 template written as a call without
            // arguments, `pt()`, which Cpp1 reads as a function type.
            const auto* templated = argument_template(node, child);
            const auto is_empty_call = [&](const auto& argument) {
                if (templated == nullptr) return false;
                const auto item = std::ranges::find_if(child.children, [&](const auto& part) {
                    return part.first == argument.first && part.last == argument.second;
                });
                return item != child.children.end() && item->kind == expression_kind::call &&
                    item->children.size() == 1 &&
                    item->children.front().kind == expression_kind::name &&
                    options_.lowering().names->scopes().takes_value_argument(
                        *templated, static_cast<std::size_t>(&argument - arguments.data()));
            };
            if (std::none_of(arguments.begin(), arguments.end(), is_type) &&
                std::none_of(arguments.begin(), arguments.end(), is_empty_call)) {
                continue;
            }
            auto text = std::string{};
            for (const auto& argument : arguments) {
                auto spelling = std::string{};
                for (auto position = argument.first; position < argument.second; ++position) {
                    if (position != argument.first) spelling += (*tokens_)[position].leading;
                    spelling += token(position);
                }
                if (!text.empty()) text += ", ";
                path_.push_back(std::size_t(-1));
                text += is_type(argument)
                    ? render_cpp1_expression_type(parse_dependent_type(
                          *tokens_, argument.first, argument.second, options_.scopes,
                          options_.point, dependent_names_in(argument.first, argument.second),
                          type_options()), options_.context)
                    : is_empty_call(argument) ? "(" + render_text(spelling) + ")"
                    : render_text(spelling);
                path_.pop_back();
            }
            texts[index] = std::move(text);
        }
        return texts;
    }

    [[nodiscard]] auto is_allocation(const expression& name) const -> bool {
        return name.kind == expression_kind::name && token(name.first) == "new" &&
            token(name.first + 1) == "<" && token(name.last - 1) == ">";
    }

    // `node`, tagged with its Cpp2 node.
    auto render(const expression& node) -> std::string {
        auto tagged = node_of(node.first, node.last, node_kind_of(node));
        // A token standing for other text, or moved at its last use, is tagged
        // by `token_text`.
        if (tagged && node.last == node.first + 1 &&
            (rewritten_at(node.first) != nullptr ||
             !lowering_detail::written_at(tagged->span, spelled(node.first)) ||
             last_use_at(node.first) != nullptr)) {
            tagged.reset();
        }
        auto scope = lowering_detail::tag_scope{tagged};
        auto text = render_node(node);
        if (!tagged) return text;
        const auto role = copies_source(node.first, node.last, text) ? piece_role::verbatim
                                                                     : piece_role::synthesized;
        return scope.close(std::move(text), role);
    }

    auto render_node(const expression& node) -> std::string {
        if (const auto root = try_roots_.find(&node); root != try_roots_.end()) {
            return root->second;
        }
        switch (node.kind) {
        case expression_kind::name:
            if (is_allocation(node)) return "cpp2_new<" + compact_template_arguments(node) + ">";
            return render_name(node);
        case expression_kind::group:
            return render_group(node);
        case expression_kind::typed_value: {
            // `:u8 = 3` is `cpp2::u8{3}`, as `u8{3}` is, and `:*const char = (p)` is
            // `std::type_identity_t<char const*>{p}`; a dependent name is
            // `typename C::value_type{}`.
            // The value is written in the braces, so the line breaks before it follow.
            const auto& value = node.children[1];
            const auto list = value.kind == expression_kind::group && value.children.size() != 1;
            const auto* written = &node.children[0];
            return (list ? value_initialized(type_of(*written), inner(value), written)
                         : one_value_initialized(type_of(*written), value, inner(value), written)) +
                line_breaks_before(node.first + 1, value.first + 1);
        }
        case expression_kind::call:
            return render_call(node);
        case expression_kind::fold:
            return render_fold(node);
        case expression_kind::subscript:
            return render_subscript(node);
        case expression_kind::conditional:
            return verbatim(node);
        case expression_kind::member:
            return render_member(node);
        case expression_kind::postfix:
            if (token(node.op) == "?" && options_.try_hoists != nullptr) return render_try(node);
            if (token(node.op) == "*") {
                const auto checked = checks(options_.lowering().checks.null_dereference);
                auto op = tagged_token(node.op, checked ? "*cpp2::impl::assert_not_null" : "*");
                return checked ? op + "(" + render(node.children.front()) + ")"
                               : op + render(node.children.front());
            }
            if (token(node.op) == "&") {
                // `&T::member` is a pointer to member only without parentheses.
                const auto& operand = node.children.front();
                auto op = tagged_token(node.op, "&");
                auto text = render(operand);
                return operand.kind == expression_kind::name && text.find("::") != std::string::npos
                    ? op + text : op + "(" + text + ")";
            }
            if (token(node.op) == "++" || token(node.op) == "--") {
                const auto& operand = node.children.front();
                if (checks_arithmetic()) {
                    return tagged_token(node.op, token(node.op) == "++" ? "cpp2::checked_increment"
                                                                        : "cpp2::checked_decrement") +
                        "(" + render(operand) + ")";
                }
                return tagged_token(node.op, token(node.op)) + render(operand);
            }
            if (token(node.op) == "~") {
                auto op = tagged_token(node.op, "~");
                return op + render(node.children.front());
            }
            return postfix_chain(node);
        case expression_kind::argument: {
            // `move xs...` expands `std::move(xs)`. A `move` or `forward` operand
            // is not also moved at its last use.
            const auto* operand = &node.children.front();
            const auto expansion = operand->kind == expression_kind::postfix &&
                token(operand->op) == "...";
            if (expansion) operand = &operand->children.front();
            const auto suffix = std::string{expansion ? "..." : ""};
            if (token(node.op) == "move") {
                return tagged_token(node.op, "std::move") + "(" + render_lvalue(*operand) + ")" + suffix;
            }
            if (token(node.op) == "forward") {
                // As upstream, `forward x.member` forwards its first identifier.
                auto text = render_lvalue(*operand);
                auto end = std::size_t{0};
                while (end < text.size() && (std::isalnum(static_cast<unsigned char>(text[end])) ||
                                             text[end] == '_')) {
                    ++end;
                }
                if (end == 0 || std::isdigit(static_cast<unsigned char>(text.front()))) {
                    return text + suffix;
                }
                return "CPP2_FORWARD(" + text.substr(0, end) + ")" + text.substr(end) + suffix;
            }
            if (token(node.op) == "out") {
                return tagged_token(node.op, "cpp2::impl::out") + "(&" + render_lvalue(*operand) + ")" +
                    suffix;
            }
            return verbatim(node);
        }
        case expression_kind::prefix:
            // `-x`, other than of a literal, is `cpp2::checked_neg(x)`.
            if (checks_arithmetic() && !expands(node) &&
                node.children.front().first == node.first + 1 &&
                token(node.first) == "-" &&
                node.children.front().kind != expression_kind::literal) {
                return tagged_token(node.first, "cpp2::checked_neg") + "(" + inner(node.children.front()) + ")";
            }
            return verbatim(node);
        case expression_kind::binary:
            return render_binary(node);
        case expression_kind::assignment:
            return render_assignment(node);
        case expression_kind::is_as:
            if (token(node.op) == "as") {
                const auto as = "cpp2::impl::" + tagged_token(node.op, "as_") + "<";
                const auto type = expression_type(node.children[1]);
                // An integer or character literal is checked at compile time.
                // The type is written first, so the line breaks before `as`
                // and in the type follow.
                const auto breaks = line_breaks_before(node.children[0].last, node.last);
                if (is_as_literal(node.children[0])) {
                    return as + type + ", " + tagged_raw(node.children[0]) + ">()" + breaks;
                }
                const auto value = render(node.children[0]);
                return as + type + ">(" + value +
                    (options_.constant ? " CPP2_SOURCE_LOCATION_NONE_AS)" : ")") + breaks;
            }
        {
            // The pattern is written inside the call, so the line breaks
            // before `is` and those of a type pattern, which keeps none, follow.
            const auto& pattern = node.children[1];
            const auto breaks = line_breaks_before(node.children[0].last,
                pattern.kind == expression_kind::sequence ? node.last : pattern.first + 1);
            if (raw(pattern) == "_") return tagged_token(node.op, "true") + breaks;
            if (const auto subject = subject_type(node.children[0])) {
                return render_is(tagged_subject(node.children[0], *subject), pattern, true, node.op) +
                    breaks;
            }
            // In a type, a name may be a type or a constant, and
            // `cpp2::impl::type_is` takes either.
            if (options_.type_argument && options_.scopes == nullptr &&
                node.children[0].kind == expression_kind::name &&
                pattern.kind == expression_kind::sequence) {
                return render_is(render(node.children[0]), pattern, true, node.op) + breaks;
            }
            return render_is(render(node.children[0]), pattern, false, node.op) + breaks;
        }
        case expression_kind::inspect:
            return render_inspect(node);
        case expression_kind::comprehension:
            return render_comprehension(node);
        case expression_kind::range:
            return "cpp2::range(" + render(node.children[0]) + "," +
                line_breaks_before(node.children[0].last, node.children[1].first + 1) +
                render(node.children[1]) +
                (token(node.op) == "..=" ? ",true)" : ")");
        case expression_kind::parameter:
            return requires_parameter(node);
        // A type requirement `typename T::y<int>;` names a dependent type,
        // and `typename v<T>;` keeps its `typename`, which a type marker drops.
        case expression_kind::requirement:
            if (token(node.first) == "typename" && node.children.size() == 1 &&
                node.children.front().first == node.first + 1) {
                auto type = type_of(node.children.front());
                type.core().has_type_marker = true;
                auto rendered = render_cpp1_expression_type(type, options_.context);
                if (!rendered.starts_with("typename ")) rendered = "typename " + rendered;
                return rendered + (token(node.last - 1) == ";" ? ";" : "");
            }
            return verbatim(node);
        case expression_kind::requires_expression: {
            ++requirements_;
            auto result = verbatim(node);
            --requirements_;
            return result;
        }
        default:
            return verbatim(node);
        }
    }

    // A requires-expression parameter as a Cpp1 declaration: `inout a: T` is `T& a`,
    // and the pack `as...: Ts` is `Ts const& ...as`.
    auto requires_parameter(const expression& node) -> std::string {
        const auto passing = node.op == node.first ? std::string_view{} : token(node.first);
        const auto* qualifier = passing == "copy" ? "" : passing == "inout" || passing == "out"
            ? "& " : passing == "move" || passing == "forward" ? "&& " : "const& ";
        const auto& type_node = node.children.front();
        // A function type has no reference qualifier, and adjusts to a pointer.
        const auto type = parse_dependent_type(*tokens_, type_node.first, type_node.last,
                                               options_.scopes, options_.point,
                                               dependent_names_in(type_node.first, type_node.last),
                                               type_options());
        auto result = render_cpp1_type_declaration(type,
            std::string{type.core().is_function() ? "" : qualifier} +
                (token(node.op + 1) == "..." ? "..." : "")
                    + std::string{token(node.op)}, options_.context);
        // The type, when it leads, tagged with its names.
        const auto alone = render_cpp1_expression_type(type, options_.context);
        if (!result.starts_with(alone)) return result;
        return tagged_type(type_node.first, type_node.last, alone) + result.substr(alone.size());
    }

    // `subject is pattern`, where `pattern` is a type-id or a value. A concept
    // declared in this translation unit tests the subject's type: `x is C<A>`
    // is `C<CPP2_TYPEOF(x), A>`. When `type_subject`, `subject` is a Cpp1 type
    // `T`, and `T is X` is `cpp2::impl::type_is<X, T>()`, whether `x is X` is
    // statically true for a value `x` of type `T`, which `cpp2::impl::is`
    // tells by returning `std::true_type`; for a constant `T`, it is `T is X`.
    // A value query outside generic code and requires-expressions is
    // `cpp2::impl::is_value`, which asserts that the value can match the
    // subject; in generic code, `cpp2::impl::is` returns `std::false_type`
    // for one that cannot.
    // The `is` keyword, if written, is token `is_token`.
    auto render_is(const std::string& subject, const expression& pattern,
                   bool type_subject = false,
                   std::optional<std::size_t> is_token = std::nullopt) -> std::string {
        const auto is = [&](std::string_view text) {
            return is_token ? tagged_token(*is_token, text) : std::string{text};
        };
        if (pattern.kind != expression_kind::sequence) {
            const auto generic = options_.scopes == nullptr || !options_.point.valid() ||
                requirements_ > 0 || options_.scopes->in_template(options_.point);
            const auto function = "cpp2::impl::" + is(generic ? "is" : "is_value") + "(";
            return function + subject + ", " + render(pattern) + ")";
        }
        const auto type = type_of(pattern);
        if (names_concept(type)) {
            if (type_subject) {
                return tagged_type(pattern.first, pattern.last,
                                   render_cpp1_constraint(type, subject, options_.context));
            }
            auto lines = macro_lines{};
            return tagged_type(pattern.first, pattern.last, render_cpp1_constraint(type,
                "CPP2_TYPEOF(" + macro_argument(subject, lines) + ")", options_.context)) +
                after_macro(lines);
        }
        if (type_subject) {
            const auto function = "cpp2::impl::" + is("type_is") + "<";
            return function + expression_type(pattern, type) + ", " + subject + ">()";
        }
        const auto function = "cpp2::impl::" + is("is") + "<";
        return function + expression_type(pattern, type) + ">(" + subject + ")";
    }

    // `text`, the Cpp1 type that the type subject `node` of an `is` or
    // `inspect` names, tagged with it.
    auto tagged_subject(const expression& node, std::string text) -> std::string {
        const auto* inner = &node;
        while (inner->kind == expression_kind::group && inner->children.size() == 1) {
            inner = &inner->children.front();
        }
        return tagged_type(inner->first, inner->last, std::move(text));
    }

    // `text`, made for the name token `index`, tagged with it.
    auto tagged_name(std::size_t index, std::string text) -> std::string {
        const auto role = spelled(index) == text ? piece_role::verbatim : piece_role::synthesized;
        return lowering_detail::tag_scope{node_of(index, index + 1, node_kind::name)}.close(
            std::move(text), role);
    }

    // `text`, made for the keyword or operator token `index`, tagged with it.
    auto tagged_token(std::size_t index, std::string_view text) -> std::string {
        return lowering_detail::tag_scope{node_of(index, index + 1, node_kind::operator_)}.close(
            std::string{text}, spelled(index) == text ? piece_role::verbatim : piece_role::synthesized);
    }

    // `node` as written, tagged with it.
    auto tagged_raw(const expression& node) -> std::string {
        return lowering_detail::tag_scope{node_of(node.first, node.last, node_kind_of(node))}.close(
            raw(node), piece_role::verbatim);
    }

    // The type `node`, or `type` parsed from it, in Cpp1.
    auto expression_type(const expression& node, std::optional<type_id> type = std::nullopt)
        -> std::string {
        // The tags made rendering it are inside the type's.
        auto rendered = lowering_detail::held_tags{};
        auto text = render_cpp1_expression_type(type ? *type : type_of(node), options_.context);
        rendered.hold();
        return tagged_type(node.first, node.last, std::move(text), &rendered);
    }

    // `text`, the rendering of the type written as tokens [first, last),
    // tagged with the type and the names in it, and with the tags `rendered`
    // holds, made rendering it.
    auto tagged_type(std::size_t first, std::size_t last, std::string text,
                     lowering_detail::held_tags* rendered = nullptr) -> std::string {
        const auto node = node_of(first, last, node_kind::type);
        if (!node) {
            if (rendered != nullptr) rendered->release();
            return text;
        }
        auto scope = lowering_detail::tag_scope{node};
        for (auto index = first; index < last; ++index) {
            const auto name = spelled(index);
            if ((*tokens_)[index].kind != expression_token_kind::identifier ||
                rewritten_at(index) != nullptr || name == "const" || name == "type" ||
                name == "typename" || name == "_") {
                continue;
            }
            const auto at = located_tokens()->position_of(index);
            if (!at) continue;
            const auto fundamental = cpp1_fundamental_spelling(name);
            static_cast<void>(lowering_detail::tag_name(
                *at, name, std::string{fundamental.empty() ? name : fundamental}));
        }
        // The names' tags are placed first.
        if (rendered != nullptr) rendered->release();
        const auto role = copies_source(first, last, text) ? piece_role::verbatim
                                                           : piece_role::synthesized;
        return scope.close(std::move(text), role);
    }

    // The declaration a type's name finds in this translation unit.
    [[nodiscard]] auto declaration_of(const type_id& type) const -> const scope_model::entry* {
        if (options_.scopes == nullptr || !options_.point.valid() ||
            type.kind != type_kind::name) {
            return nullptr;
        }
        auto name = std::string{type.is_global ? "::" : ""};
        for (const auto& component : type.components) {
            name += (&component == &type.components.front() ? "" : "::") + component.identifier;
        }
        const auto* found = options_.scopes->lookup(name, options_.point);
        // A member of an alias of a specialization, as `f` in `A<int>::f`.
        if (found == nullptr && type.components.size() > 1) {
            auto qualifier = type;
            qualifier.components.pop_back();
            if (const auto* owner = declaration_of(qualifier); owner != nullptr) {
                found = options_.scopes->member(*owner, type.components.back().identifier);
            }
        }
        return found != nullptr ? options_.scopes->resolve(*found) : nullptr;
    }

    // Whether `type` names a concept declared in this translation unit.
    [[nodiscard]] auto names_concept(const type_id& type) const -> bool {
        const auto* found = declaration_of(type);
        return found != nullptr && found->kind == scope_model::entry_kind::concept_declaration;
    }

    // Whether the name `node` finds a type this translation unit declares, or
    // an alias of one.
    [[nodiscard]] auto names_type(const expression& node) const -> bool {
        const auto* found = declaration_of(type_of(node));
        return found != nullptr && found->kind == scope_model::entry_kind::type;
    }

    enum class receiver_kind : std::uint8_t { unknown, none, all, some };

    // Whether the overloads of the function that the qualified name `node`,
    // `N::f`, finds in this translation unit have a `this` parameter: none,
    // all, or some of them, or unknown when it finds no such function.
    [[nodiscard]] auto member_function_overloads(const expression& node) const -> receiver_kind {
        const auto* found = declaration_of(type_of(node));
        if (found == nullptr || found->kind != scope_model::entry_kind::function) {
            return receiver_kind::unknown;
        }
        auto members = 0;
        auto others = 0;
        for (const auto* overload : options_.scopes->overloads(*found)) {
            if (overload->kind != scope_model::entry_kind::function) continue;
            ++(overload->has_this ? members : others);
        }
        return others == 0 ? receiver_kind::all
            : members == 0 ? receiver_kind::none : receiver_kind::some;
    }

    // Whether the qualifier of `node`, which ends at `separator`, names a base
    // of the type whose members are visible, as `Base` in `Base::f`, or an
    // element of a pack of bases.
    [[nodiscard]] auto names_base_member(const expression& node, std::size_t separator) const
        -> bool {
        if (options_.scopes == nullptr || !options_.point.valid()) return false;
        const auto* type = options_.scopes->enclosing_type(options_.point);
        if (type == nullptr || type->bases.empty()) return false;
        // `::B` names the base `B` too, as does an alias of it.
        const auto spelling = [&](type_id type) {
            auto followed = chain<const scope_model::entry*>{};
            while (true) {
                const auto* found = declaration_of(type);
                if (found == nullptr || found->kind != scope_model::entry_kind::type ||
                    found->alias.empty() || found->is_template || !followed.add(found)) {
                    break;
                }
                type = parse_type(found->alias);
            }
            auto text = render_cpp1_expression_type(type, options_.context);
            return text.starts_with("::") ? text.substr(2) : text;
        };
        const auto qualifier = spelling(with_declared_types(
            parse_dependent_type(*tokens_, node.first, separator, options_.scopes,
                                 options_.point, {}, type_options()),
            options_));
        return std::ranges::any_of(type->bases, [&](const type_id& base) {
            return spelling(base.kind == type_kind::pack ? base.children.front() : base) ==
                qualifier;
        });
    }

    // Whether `node`, as `l<T>`, is an unqualified name with template
    // arguments that finds an object with an `operator()` template.
    [[nodiscard]] auto holds_generic_function(const expression& node) const -> bool {
        if (options_.scopes == nullptr || node.kind != expression_kind::name ||
            last_separator(node) || !has_template_arguments(node) ||
            (*tokens_)[node.first].kind != expression_token_kind::identifier) {
            return false;
        }
        // A capture `c$` names what `c` names where its function expression appears.
        const auto bound = bound_entry(node.first);
        const auto* found = bound ? *bound
                                  : options_.scopes->lookup(token(node.first), options_.point);
        if (found != nullptr) found = options_.scopes->resolve(*found);
        return found != nullptr && options_.scopes->has_operator_call_template(*found);
    }

    // Whether the qualifier of `node`, which ends at `separator`, names a
    // class: a type or a type template parameter this translation unit
    // declares, a name with template arguments, which no namespace has, or a
    // standard class.
    [[nodiscard]] auto qualifier_names_class(const expression& node, std::size_t separator) const
        -> bool {
        const auto qualifier = parse_dependent_type(*tokens_, node.first, separator,
                                                    options_.scopes, options_.point, {},
                                                    type_options());
        if (qualifier.kind != type_kind::name) return false;
        if (std::ranges::any_of(qualifier.components, &type_name_component::has_arguments) ||
            standard_class(qualifier)) {
            return true;
        }
        const auto* found = declaration_of(qualifier);
        return found != nullptr && (found->kind == scope_model::entry_kind::type ||
            (found->kind == scope_model::entry_kind::template_parameter && found->type.empty()));
    }

    // Whether `type` is a standard string, container, smart pointer, path or view,
    // as `std::string`, a class with no static function that takes it.
    [[nodiscard]] static auto standard_class(const type_id& type) -> bool {
        return known_types::is_owning_standard(type) || known_types::is_standard_view(type);
    }

    // Whether the qualifier of `node`, which ends at `separator`, names the
    // declared type of the receiver `object` and no declaration here or
    // standard class, as a type from a `.h2` header, which is a class whose
    // function may be static.
    [[nodiscard]] auto qualifier_names_unknown_receiver_type(
        const expression& node, std::size_t separator, const expression& object) const -> bool {
        const auto* type = receiver_type(object);
        if (type == nullptr || type->kind != type_kind::name) return false;
        const auto qualifier = parse_dependent_type(*tokens_, node.first, separator,
                                                    options_.scopes, options_.point, {},
                                                    type_options());
        const auto spelling = [this](const type_id& value) {
            auto text = render_cpp1_expression_type(value, options_.context);
            return text.starts_with("::") ? text.substr(2) : text;
        };
        return qualifier.kind == type_kind::name && declaration_of(qualifier) == nullptr &&
            !standard_class(qualifier) && spelling(qualifier) == spelling(*type);
    }

    // The Cpp1 type that the subject of an `is` or `inspect` names when it is
    // visibly a type: a fundamental type, a template type parameter, or a type
    // this translation unit declares or an alias of one, plainly or qualified,
    // or a type-id marked `type`, possibly parenthesized.
    [[nodiscard]] auto subject_type(const expression& node) const -> std::optional<std::string> {
        if (node.kind == expression_kind::group && node.children.size() == 1 &&
            !is_list_group(*tokens_, node)) {
            return subject_type(node.children.front());
        }
        if (node.kind != expression_kind::name) return std::nullopt;
        const auto type = type_of(node);
        const auto* found = declaration_of(type);
        if (type.kind == type_kind::fundamental || names_type(node) ||
            (*tokens_)[node.first].type_marker ||
            (found != nullptr && found->kind == scope_model::entry_kind::template_parameter &&
             found->type.empty())) {
            return render_cpp1_expression_type(type, options_.context);
        }
        return std::nullopt;
    }

    // The typed value `:T = items`: `T{items}`, or `std::type_identity_t<T>{items}`
    // when `T` is not a name or a simple type specifier, such as `char const*`;
    // the type is tagged with `written`, its tokens, when given.
    auto value_initialized(const type_id& type, const std::string& items = {},
                           const expression* written = nullptr) -> std::string {
        const auto spelling = written_type(type, written);
        return (type.kind == type_kind::name || is_simple_type_specifier(type, true)
                    ? spelling : "std::type_identity_t<" + spelling + ">") +
            "{" + items + "}";
    }

    // The typed value `:T = x` of one value `x`, rendered as `rendered`:
    // `cpp2::impl::braced<T>(x)` when `T{x}` could take an `x` that is
    // already a `T` as an initializer_list's element, else `T{x}`.
    auto one_value_initialized(const type_id& type, const expression& value,
                               const std::string& rendered, const expression* written = nullptr)
        -> std::string {
        if (value_initializes_through_braced(type, *tokens_, value, options_.scopes,
                                             options_.point)) {
            return "cpp2::impl::braced<" + written_type(type, written) + ">(" + rendered + ")";
        }
        return value_initialized(type, rendered, written);
    }

    // `type` in Cpp1, tagged with `written`, its tokens, when given.
    auto written_type(const type_id& type, const expression* written) -> std::string {
        auto text = render_cpp1_expression_type(type, options_.context);
        return written == nullptr ? text : tagged_type(written->first, written->last, std::move(text));
    }

    // An inspect alternative's value initializes the result type as
    // `:T = value` does, so `x` is `T{x}` or `cpp2::impl::braced<T>(x)`, and a
    // list `(a, b)`, `()` or `((a, b))` is `T{a, b}`, `T{}` or `T{{a, b}}`, and
    // `(xs...)` is `T{xs...}`.
    auto alternative_value(const expression& value, const type_id& type) -> std::string {
        return is_list_value(value) ? value_initialized(type, inner(value))
                                    : one_value_initialized(type, value, render(value));
    }

    // An alternative's value with the `static_assert` that it initializes the
    // result type, from its unevaluated copy `checked`. A requires-expression
    // cannot hold a lambda that captures, Clang 21 crashes on a lambda in one
    // whose body passes a lambda to a template, and the copy of an inspect is
    // not a constant expression, so a value holding a function expression or
    // a comprehension, or an inspect in a template argument, has no
    // assertion, and only the Cpp1 initialization rejects it.
    auto returned_alternative(const expression& value, const type_id& type) -> std::string {
        auto result = std::string{};
        if (!holds_capture(*tokens_, value.first, value.last, true) &&
            !holds_inspect_argument(value)) {
            // The checks of the value are unevaluated, where a UFCS call cannot
            // capture; the check is tagged with the value.
            auto scope = lowering_detail::tag_scope{node_of(value.first, value.last, node_kind_of(value))};
            ++requirements_;
            ++unevaluated_values_;
            const auto checked = alternative_value(value, type);
            --unevaluated_values_;
            --requirements_;
            // The evaluated copy goes back to the value's first line.
            const auto lines = std::ranges::count(checked, '\n');
            result = scope.close("static_assert(requires { " + checked + "; }, \"" +
                std::string{inspect_value_message} + "\");") + " " +
                (lines == 0 ? std::string{}
                            : std::string{line_back_prefix} + std::to_string(lines) + " ");
        }
        return result + "return " + alternative_value(value, type) + ";";
    }

    // The compile-time condition that one of `patterns` may match a subject of
    // its type, unless every one may: a test of a concept holds, and any other
    // test is not `std::false_type`. A value holding a lambda that captures,
    // which `decltype` cannot hold, may match.
    // `is_token` is the `is` of a single pattern.
    auto applicable(const std::vector<const expression*>& patterns, const std::string& subject,
                    std::optional<std::size_t> is_token = std::nullopt) -> std::string {
        auto result = std::string{};
        for (const auto* pattern : patterns) {
            if (pattern->kind != expression_kind::sequence && holds_capture(*pattern)) return {};
            const auto test = render_is(subject, *pattern, false, is_token);
            result += (result.empty() ? "" : " || ") +
                (pattern->kind == expression_kind::sequence && names_concept(type_of(*pattern))
                     ? test : "!std::is_same_v<decltype(" + test + "), std::false_type>");
        }
        return result;
    }

    [[nodiscard]] auto type_options() const -> type_parse_options {
        return {.type_operators = options_.type_operators ||
                                  options_.lowering().experiments.enabled("type-operators")};
    }

    [[nodiscard]] auto type_of(const expression& node) const -> type_id {
        return with_declared_types(parse_dependent_type(*tokens_, node.first, node.last,
            options_.scopes, options_.point, dependent_names_in(node.first, node.last),
            type_options()), options_);
    }

    // An immediately invoked lambda, capturing by reference in a function,
    // testing each alternative in order, as
    // independent `if`s: an alternative whose value is invalid or not
    // convertible to the result type, or whose guard fails, falls through to the next. The lambda ends in
    // `std::terminate()` unless an alternative matches anything. The subject is
    // unused when every alternative is a wildcard. A subject that is visibly a
    // type is tested as the type, as `T is X` is.
    auto render_inspect(const expression& node) -> std::string {
        const auto qualifier = std::string{token(node.first + 1) == "constexpr" ? "constexpr " : ""};
        const auto result_type = type_of(node.children[1]);
        const auto type = render_cpp1_expression_type(result_type, options_.context);
        const auto type_subject = subject_type(node.children[0]);
        const auto subject = type_subject ? tagged_subject(node.children[0], *type_subject)
                                          : std::string{"__cpp2_expr"};
        // In the unevaluated copy of an enclosing alternative's value, an
        // inspect is its subject and a prvalue of its result type, so each
        // nested inspect is rendered once.
        if (unevaluated_values_ > 0) {
            const auto value = "std::declval<" + type + "(&)()>()()";
            return type_subject ? value : "(void(" + render(node.children[0]) + "), " + value + ")";
        }
        // The subject is the argument of the lambda, so the temporaries it
        // refers to live until the inspect's full-expression ends. Its
        // parameter's type is the subject's, so outside a template the
        // alternatives are checked there. A subject that renders as a lambda
        // may have a closure type that a second copy would not name, or name a
        // local, which GCC does not capture in a parameter's type; it and a
        // subject with `++` or `--` are a generic lambda's argument, and the
        // alternatives are in a lambda that is not generic, since Clang
        // mis-substitutes a lambda in a requires-expression directly in a
        // generic lambda in a template. The generic lambda's return type is
        // deduced, since Clang does not instantiate one whose return type is
        // given when a concept's definition calls it. In a template, so is a
        // subject with a UFCS call, whose generic lambda in a parameter's type
        // crashes Clang 20, or with a checked division, which Clang 21 cannot
        // compile in a parameter's type in a function template.
        // A constexpr subject is a copy, since a reference to a temporary or a
        // local is not a constant expression.
        const auto argument = !type_subject && qualifier.empty();
        // The subject's tags go with it after the alternatives.
        auto argument_tags = lowering_detail::held_tags{};
        const auto argument_text = argument ? render(node.children[0]) : std::string{};
        argument_tags.hold();
        const auto generic = argument && (!subject_typed_by_copy(node.children[0]) ||
            ((argument_text.find("CPP2_UFCS") != std::string::npos ||
              argument_text.find("CPP2_ASSERT_NOT_ZERO") != std::string::npos) &&
             (options_.scopes == nullptr || options_.scopes->in_template(options_.point))));
        const auto& subject_node = node.children[0];
        const auto line_breaks = [&](std::size_t first, std::size_t last) {
            auto count = std::size_t{0};
            for (auto index = first; index < last; ++index) {
                count += static_cast<std::size_t>(std::ranges::count((*tokens_)[index].leading, '\n'));
            }
            return count;
        };
        // The type's copy of the subject is on the subject's lines.
        const auto typed_text = argument && !generic
            ? std::string(line_breaks(node.first + 1, subject_node.first + 1), '\n') +
                render(subject_node)
            : std::string{};
        const auto returned = expression_type(node.children[1], result_type);
        auto result = "[" + capture_default() + "] (" +
            (!argument ? std::string{} : generic ? "[[maybe_unused]] auto&& __cpp2_expr"
                : "[[maybe_unused]] decltype((" + typed_text + "))&& __cpp2_expr") + ") -> " +
            (generic ? "decltype(auto) { return [&] () -> " + returned + " {" : returned + " {");
        ++inspect_bodies_;
        if (!type_subject && !argument) {
            result += " [[maybe_unused]] constexpr auto __cpp2_expr = " + render(subject_node) + ";";
        }
        // The alternatives begin on their lines.
        const auto written = static_cast<std::size_t>(std::ranges::count(result, '\n'));
        const auto before_alternatives = line_breaks(node.first + 1,
            node.children.size() > 2 ? node.children[2].first : node.last - 1);
        if (before_alternatives > written) result += std::string(before_alternatives - written, '\n');
        auto wildcard = false;
        // The conditions under which an unguarded tuple pattern takes the
        // subject apart, so matches it.
        auto taken_apart = std::string{};
        for (auto index = std::size_t{2}; index < node.children.size(); ++index) {
            const auto& alternative = node.children[index];
            const auto& pattern = alternative.children[0];
            const auto parts = inspect_alternative_of(*tokens_, alternative);
            const auto names = bound_names(parts);
            bound_names_.insert(bound_names_.end(), names.begin(), names.end());
            result += leading(alternative.first);
            // The guard and the value begin on their lines.
            const auto start = result.size();
            const auto on_line = [&](std::size_t token) {
                const auto needed = line_breaks(alternative.first + 1, token + 1);
                const auto written = static_cast<std::size_t>(
                    std::count(result.begin() + static_cast<std::ptrdiff_t>(start), result.end(), '\n'));
                if (needed > written) result += std::string(needed - written, '\n');
            };
            const auto on_value_line = [&] { on_line(parts.value->first); };
            if (pattern.kind == expression_kind::sequence && raw(pattern) == "_" &&
                parts.matches_anything() && names.empty()) {
                on_value_line();
                result += returned_alternative(*parts.value, result_type);
                bound_names_.resize(bound_names_.size() - names.size());
                wildcard = true;
                break;
            }
            // The value and guard follow the tests in the output.
            auto value_tags = lowering_detail::held_tags{};
            const auto returns = returned_alternative(*parts.value, result_type);
            const auto guard = parts.guard != nullptr ? render(*parts.guard) : std::string{};
            value_tags.hold();
            bound_names_.resize(bound_names_.size() - names.size());
            // An alternative whose patterns cannot match a subject of its type
            // is left out, its guard and value included. The tests of a type
            // subject, and of `inspect constexpr`, are constant, and leave it
            // out themselves. The tests and bindings, each a copy of the
            // patterns, are on one line.
            const auto test_qualifier = type_subject ? std::string{"constexpr "} : qualifier;
            const auto is_token = parts.patterns.size() == 1 ? std::optional{alternative.first} : std::nullopt;
            const auto applies = !test_qualifier.empty() || parts.wildcard ? std::string{}
                : on_one_line(applicable(parts.patterns, subject, is_token));
            const auto open_applies = applies.empty()
                ? std::string{} : "if constexpr( " + applies + " ) { ";
            const auto close_applies = open_applies.empty() ? "" : " }";
            const auto [condition, bindings] =
                pattern_branch(parts, subject, type_subject.has_value(), is_token);
            result += open_applies;
            result += condition.empty() ? "{ "
                : "if " + test_qualifier + "(" + on_one_line(condition) + ") { ";
            // An alternative whose bindings are invalid for the subject's type,
            // and whose test then fails, is left out.
            const auto valid_bindings = binding_guards(parts, subject);
            value_tags.release();
            // A tuple pattern is left out where the subject is not a type that
            // a structured binding takes apart, so it is not the wildcard.
            const auto takes_apart = parts.destructuring != nullptr && [&] {
                const auto compared = lowering_detail::discarded_tags{};
                return matched_value(parts, subject) == subject;
            }();
            for (const auto& valid : valid_bindings) result += "if constexpr( " + valid + " ) ";
            if (!valid_bindings.empty()) result += "{ ";
            result += on_one_line(bindings);
            if (!guard.empty()) {
                on_line(parts.guard->first);
                result += "if (" + guard + ") { ";
            }
            on_value_line();
            result += guard.empty() ? returns : returns + " }";
            result += valid_bindings.empty() ? " }" : " } }";
            result += close_applies;
            if (parts.matches_anything() && !takes_apart) {
                wildcard = true;
                break;
            }
            if (parts.matches_anything()) {
                taken_apart += (taken_apart.empty() ? "" : " || ") + valid_bindings.front();
            }
        }
        // An inspect whose only alternatives that match anything are tuple
        // patterns, which validation accepts without `is _`, takes its subject
        // apart.
        if (!wildcard && !taken_apart.empty()) {
            result += " static_assert(" + taken_apart + ", \"no tuple pattern of this inspect "
                "takes the subject apart, and it has no 'is _'\");";
        }
        if (!wildcard) result += " std::terminate();";
        --inspect_bodies_;
        result += leading(node.last - 1) + "}(";
        argument_tags.release();
        // The subject is evaluated after the alternatives, on its own lines:
        // its text has its own line breaks, but not those after it, which
        // the text after the inspect then goes ahead over.
        const auto in_subject = line_breaks(subject_node.first + 1, subject_node.last);
        const auto after = line_breaks(subject_node.last, node.last);
        if (argument_text.empty() || in_subject + after == 0) {
            return generic ? result + "); }(" + argument_text + ")" : result + argument_text + ")";
        }
        const auto subject_text = std::string{line_back_prefix} +
            std::to_string(in_subject + after) + " " + argument_text;
        return (generic ? result + "); }(" + subject_text + ")" : result + subject_text + ")") +
            lines_ahead(static_cast<std::ptrdiff_t>(after));
    }

    // Whether the type of the subject `node` is named by a second copy of it:
    // it holds no function expression, inspect or for-comprehension, which
    // render as lambdas that may name locals, no `++` or `--`, which Clang
    // reports as having no effect in `decltype`, and no unqualified call of a
    // member function, which GCC does not call on `this` in the parameter's
    // type of a lambda in another lambda, as in a nested inspect or a contract.
    [[nodiscard]] auto subject_typed_by_copy(const expression& node) const -> bool {
        for (auto index = node.first; index < node.last; ++index) {
            const auto& value = (*tokens_)[index];
            if (value.text.starts_with("__cpp2_function_expression_") ||
                value.text == "++" || value.text == "--" ||
                (value.kind == expression_token_kind::identifier &&
                 (value.text == "inspect" || value.text == "for"))) {
                return false;
            }
            if (value.kind == expression_token_kind::identifier && token(index + 1) == "(" &&
                (index == 0 || (token(index - 1) != "." && token(index - 1) != "::")) &&
                options_.scopes != nullptr && options_.point.valid()) {
                const auto* found = options_.scopes->lookup(value.text, options_.point);
                if (found != nullptr && found->kind == scope_model::entry_kind::function &&
                    options_.scopes->overload_has_this(*found)) {
                    return false;
                }
            }
        }
        return true;
    }

    // Whether `node` holds an inspect in a template argument list, outside the
    // alternatives of an inspect, which the unevaluated copy leaves out.
    [[nodiscard]] static auto holds_inspect_argument(const expression& node,
                                                     bool argument = false) -> bool {
        if (node.kind == expression_kind::inspect) {
            return argument || holds_inspect_argument(node.children.front());
        }
        return std::ranges::any_of(node.children, [&](const expression& child) {
            return holds_inspect_argument(child, argument || node.kind == expression_kind::name);
        });
    }

    // Whether the unevaluated copy of `node` holds a comprehension or a
    // function expression that may capture, which render as capturing lambdas.
    [[nodiscard]] auto holds_capture(const expression& node) const -> bool {
        return holds_capture(*tokens_, node.first, node.last);
    }

    // Whether tokens [first, last), or an interpolation in one of them, hold
    // a comprehension or a function expression that may capture, or with
    // `any` any function expression, other than in the alternatives of an
    // inspect, which the unevaluated copy leaves out.
    [[nodiscard]] auto holds_capture(const std::vector<expression_token>& tokens,
                                     std::size_t first, std::size_t last,
                                     bool any = false) const -> bool {
        auto inspects = 0;
        for (auto index = first; index < last; ++index) {
            const auto& value = tokens[index];
            // The first `{` after an inspect begins the latest one's alternatives.
            if (value.text == "inspect" && value.kind == expression_token_kind::identifier) {
                ++inspects;
            }
            if (value.text == "{" && inspects > 0) {
                --inspects;
                for (auto depth = 1; depth > 0 && index + 1 < last;) {
                    const auto& text = tokens[++index].text;
                    depth += text == "{" ? 1 : text == "}" ? -1 : 0;
                }
                continue;
            }
            if (value.text == "for" && value.kind != expression_token_kind::string) return true;
            if (value.text.starts_with("__cpp2_function_expression_") &&
                (any || options_.capture_free_lambdas == nullptr ||
                 !options_.capture_free_lambdas->contains(value.text))) {
                return true;
            }
            if (value.kind != expression_token_kind::string) continue;
            for (const auto& nested : interpolated_expressions(value.text)) {
                const auto parsed = parse_expression_text(nested);
                if (holds_capture(parsed.tokens, 0, parsed.tokens.size(), any)) return true;
            }
        }
        return false;
    }

    // The names an alternative binds, other than `_`.
    [[nodiscard]] auto bound_names(const inspect_alternative& parts) const
        -> std::vector<std::string> {
        auto names = std::vector<std::string>{};
        if (parts.destructuring != nullptr) {
            for (const auto& item : parts.destructuring->children) {
                if (token(item.first) != "_") names.emplace_back(token(item.first));
            }
        }
        if (parts.binding != nullptr) names.emplace_back(token(parts.binding->first));
        return names;
    }

    // The value an alternative's bindings name: the one type's `as` or, for a
    // template, the subject (`cpp2::impl::bound_value`), or the subject
    // itself for a concept, whose test is of the subject's type, or a list.
    auto matched_value(const inspect_alternative& parts, const std::string& subject)
        -> std::string {
        const auto& patterns = parts.patterns;
        if (patterns.size() != 1 || parts.wildcard ||
            patterns.front()->kind != expression_kind::sequence) {
            return subject;
        }
        const auto type = type_of(*patterns.front());
        return names_concept(type) ? subject
            : "cpp2::impl::bound_value<" + render_cpp1_expression_type(type, options_.context) +
                ">(" + subject + ")";
    }

    // The compile-time conditions, nested in turn, under which an
    // alternative's bindings are valid: in a template the subject may not
    // convert to the tested type (`bound_value` is invalid or yields
    // `nonesuch`), may fail statically every test of the types and concepts
    // whose binding is the subject, or may not be a type that a structured
    // binding takes apart. Their copies of the matched value are on one line.
    auto binding_guards(const inspect_alternative& parts, const std::string& subject)
        -> std::vector<std::string> {
        if (parts.destructuring == nullptr && parts.binding == nullptr) return {};
        const auto matched = matched_value(parts, subject);
        const auto copy = on_one_line(matched);
        if (matched != subject) {
            return {"requires{" + copy + ";}",
                    "!std::is_same_v<CPP2_TYPEOF((" + copy + ")), cpp2::nonesuch_>"};
        }
        auto result = std::vector<std::string>{};
        if (parts.destructuring != nullptr) {
            result.push_back("cpp2::impl::destructurable<CPP2_TYPEOF(" + copy + "), " +
                             std::to_string(parts.destructuring->children.size()) + ">");
        }
        return result;
    }

    // The condition and the bindings of an `is` alternative,
    // `is T(a, _) | U as c`, testing the value that
    // `subject` names, or the type when `type_subject`; the condition is empty
    // for `_` and a tuple pattern. `is_token` is the `is` of a single pattern.
    auto pattern_branch(const inspect_alternative& parts, const std::string& subject,
                        bool type_subject = false, std::optional<std::size_t> is_token = std::nullopt)
        -> std::pair<std::string, std::string> {
        auto condition = std::string{};
        if (!parts.wildcard) {
            for (const auto* pattern : parts.patterns) {
                condition += (condition.empty() ? "" : " || ") +
                    render_is(subject, *pattern, type_subject, is_token);
            }
        }
        auto bindings = std::string{};
        if (parts.destructuring == nullptr && parts.binding == nullptr) return {condition, bindings};
        const auto matched = matched_value(parts, subject);
        if (parts.destructuring != nullptr) {
            // Tagged as the destructuring, where Clang reports a type it cannot take apart.
            const auto& list = *parts.destructuring;
            auto scope = lowering_detail::tag_scope{node_of(list.first, list.last, node_kind_of(list))};
            auto names = std::string{};
            auto unused = 0;
            for (const auto& item : parts.destructuring->children) {
                const auto name = token(item.first);
                names += (names.empty() ? "" : ", ") +
                    (name == "_" ? "__cpp2_unused_" + std::to_string(unused++)
                                 : tagged_name(item.first, cpp1_identifier(name)));
            }
            bindings += "[[maybe_unused]] auto&& " + scope.close("[" + names + "]") + " = " + matched + "; ";
        }
        if (parts.binding != nullptr) {
            bindings += "[[maybe_unused]] auto&& " +
                tagged_name(parts.binding->first, cpp1_identifier(token(parts.binding->first))) + " = " +
                matched + "; ";
        }
        return {condition, bindings};
    }

    // `cpp2::comprehend(range, [guard,] value)` with the guard and value as
    // lambdas over the bound name, or `cpp2::comprehend_bind` when the value is
    // an inner comprehension (experiment `comprehension`). The lambdas capture
    // by reference (nothing outside a function), except the names bound by
    // enclosing generators that their body names, which they copy: the
    // enclosing lambda has returned when a lazy view calls them. A name in a
    // comprehension is not moved from, since the view may run later.
    auto render_comprehension(const expression& node) -> std::string {
        const auto& value = node.children.back();
        const auto name = cpp1_identifier(token(node.children[1].first));
        const auto capture = [&, enclosing = bound_names_](const std::string& body) {
            auto result = "[" + capture_default();
            for (const auto& bound : enclosing) {
                if (detail::names_word(body, bound)) {
                    result += (result.size() > 1 ? ", " : "") + bound;
                }
            }
            return result + "]";
        };
        // Line breaks and comments before a keyword are kept; plain spaces are not.
        const auto spacing = [&](std::size_t index) {
            const auto text = leading(index);
            const auto begin = text.find_first_not_of(' ');
            return begin == std::string::npos ? std::string{} : text.substr(begin);
        };
        const auto lambda = [&](std::size_t keyword, const std::string& body) {
            return spacing(keyword) + capture(body) + "(auto const& " + name + ") { return " +
                body + "; }";
        };
        ++lvalue_operands_;
        // A list range `(a, b)`, also in grouping parentheses, is an array the
        // view holds.
        const auto* range = &node.children[0];
        while (range->kind == expression_kind::group && range->children.size() == 1 &&
               range->children.front().kind == expression_kind::group) {
            range = &range->children.front();
        }
        auto source = render(*range);
        if (is_list_group(*tokens_, *range) && !range->children.empty() && source.size() >= 2) {
            source = "std::array{" + source.substr(1, source.size() - 2) + "}";
        }
        auto result = std::string{value.kind == expression_kind::comprehension
                                      ? "cpp2::comprehend_bind(" : "cpp2::comprehend("} +
            spacing(node.children[0].first) + source;
        bound_names_.push_back(name);
        if (node.children.size() == 4) {
            result += ", " + lambda(node.children[2].first - 1, render(node.children[2]));
        }
        result += ", " + lambda(node.op, render(value)) + ")";
        bound_names_.pop_back();
        --lvalue_operands_;
        return result;
    }

    // An operand that is not moved from on a last use.
    auto render_lvalue(const expression& node) -> std::string {
        ++lvalue_operands_;
        auto text = render(node);
        --lvalue_operands_;
        return text;
    }

    // A group's contents, or the whole expression for anything else.
    auto inner(const expression& node) -> std::string {
        auto text = render(node);
        if (node.kind == expression_kind::group && text.size() >= 2) {
            return lowering_detail::retagged(text, text.substr(1, text.size() - 2), 1);
        }
        return text;
    }

    auto render_group(const expression& node) -> std::string {
        const auto& open = (*tokens_)[node.first];
        if (node.children.empty() && node.first > 0 && (*tokens_)[node.first + 1].leading.empty() &&
            std::all_of(open.leading.begin(), open.leading.end(),
                [](char c) { return std::isspace(static_cast<unsigned char>(c)); })) {
            const auto previous = token(node.first - 1).back();
            if (previous == '(' || previous == ',' || previous == ':' || previous == '=') {
                return "{}";
            }
        }
        // A trailing comma is ignored, so `(x,)` is the grouping `(x)`.
        if (node.children.size() == 1 && token(node.last - 2) == ",") {
            return splice(node.first, node.last - 2, node.children, render_children(node)) +
                line_breaks_before(node.last - 2, node.last) + ")";
        }
        return verbatim(node, render_list_items(node));
    }

    // Whether the group item `node` is a nonempty list, or a grouped one,
    // `((a, b))`, which is one braced element.
    [[nodiscard]] auto is_braced_item(const expression& node) const -> bool {
        if (is_list_group(*tokens_, node)) return !node.children.empty();
        return node.kind == expression_kind::group && node.children.size() == 1 &&
            is_braced_item(node.children.front());
    }

    // The items of the group `node`. Cpp2 has no comma operator, so a list
    // inside a list is a nested initializer: `(("a", 1), ("b", 2))` is
    // `{{"a", 1}, {"b", 2}}`, `((xs...))` is `{{xs...}}`, and a grouped
    // list `(((a, b)), c)` is `{{{a, b}}, c}`.
    auto render_list_items(const expression& node) -> std::vector<std::string> {
        auto texts = render_children(node);
        for (std::size_t index = 0; index < node.children.size(); ++index) {
            const auto& child = node.children[index];
            auto& text = texts[index];
            const auto open = text.find('(');
            if (is_braced_item(child) && open != std::string::npos && text.back() == ')') {
                auto braced = text;
                braced[open] = '{';
                braced.back() = '}';
                text = lowering_detail::retagged(text, std::move(braced), 0);
            }
        }
        return texts;
    }

    [[nodiscard]] auto has_trailing_comma(const expression& node) const -> bool {
        return (token(node.op) == "(" || token(node.op) == "[") && node.children.size() > 1 &&
            node.last >= node.first + 3 &&
            token(node.last - 2) == "," && node.children.back().last == node.last - 2;
    }

    enum class call_kind : std::uint8_t { ordinary, ufcs, member, member_template };

    // How the call `node` calls: an ordinary call, or for `x.f(args)` what
    // `call_of` decides; with `member_calls`, a call that calls no function
    // object is a member call unless `x` visibly has no members.
    [[nodiscard]] auto call_kind_of(const expression& node) const -> call_kind {
        const auto& callee = node.children.front();
        if (callee.kind != expression_kind::member || token(callee.op) != "." ||
            token(node.op) != "(") {
            return call_kind::ordinary;
        }
        const auto& member = callee.children[1];
        const auto templated = member.kind == expression_kind::name &&
            !last_separator(member) && has_template_arguments(member);
        const auto call = call_of(node);
        // A support name, and a qualified name that lookup can resolve, is
        // called directly, not through a lambda, and so is `f(x, args)` for a
        // receiver of fundamental type.
        if (options_.member_calls && !names_support(member) && !calls_object(node) &&
            (options_.scopes == nullptr || !last_separator(member))) {
            if (call ? call->kind == cppfrontier::call_kind::free
                     : fundamental_receiver(callee.children[0])) {
                return call_kind::ufcs;
            }
            return templated ? call_kind::member_template : call_kind::member;
        }
        if (call && call->kind == cppfrontier::call_kind::member) {
            return templated ? call_kind::member_template : call_kind::member;
        }
        return call_kind::ufcs;
    }

    // What the call `x.f(args)` or `x.f<T>(args)` of an unqualified `f`,
    // `node`, calls: the name table's decision where the text knows its
    // source position, else `decide_member_call`'s at `point`; none for
    // another call or without scopes.
    [[nodiscard]] auto call_of(const expression& node) const -> std::optional<member_call> {
        const auto& member = node.children.front().children[1];
        if (member.kind != expression_kind::name || last_separator(member) ||
            token(member.first) == "operator" ||
            (member.last != member.first + 1 && !has_template_arguments(member))) {
            return std::nullopt;
        }
        const auto* bound = binding(member.first);
        if (bound != nullptr && bound->call.kind != cppfrontier::call_kind::none) {
            if (options_.lowering().call_shadow != nullptr) shadow_call(node, member, bound->call);
            return bound->call;
        }
        if (options_.scopes == nullptr) return std::nullopt;
        if (!options_.point.valid()) return member_call{cppfrontier::call_kind::ufcs};
        return decided_call(node);
    }

    // `decide_member_call` for the call `node` at `point`.
    [[nodiscard]] auto decided_call(const expression& node) const -> member_call {
        const auto& member = node.children.front().children[1];
        auto site = member_call_site{token(member.first),
                                     has_template_arguments(member) && !last_separator(member),
                                     call_receiver_of(node.children.front().children[0])};
        site.operands = [&] {
            const auto expansions = std::count_if(node.children.begin() + 1, node.children.end(),
                [&](const expression& argument) {
                    return argument.kind == expression_kind::postfix &&
                        token(argument.op) == "...";
                });
            return std::pair{node.children.size(), static_cast<std::size_t>(expansions)};
        };
        return decide_member_call(site, *options_.scopes, options_.point);
    }

    // Compares the name table's decision `bound` for the call `node` with
    // `decide_member_call`'s at `point`, for the binding shadow check.
    auto shadow_call(const expression& node, const expression& member,
                     const member_call& bound) const -> void {
        if (options_.scopes == nullptr || !options_.point.valid()) return;
        const auto decided = decided_call(node);
        static constexpr const char* kinds[] = {"none", "member", "ufcs", "free"};
        const auto at = source_->position_of(member.first);
        const auto hidden = [&](const member_call& call) {
            return call.hidden == nullptr ? std::string{}
                                          : " " + hidden_function_name(*call.hidden, *options_.scopes);
        };
        const auto here = options_.scopes->at(*at);
        const auto point = here.scope != options_.point.scope ||
            here.ordinal != options_.point.ordinal;
        auto line = std::to_string(at->line) + ":" + std::to_string(at->column) + ": call_kind: " +
            (options_.member_calls ? "member-calls" : "body") + ": " +
            kinds[static_cast<int>(decided.kind)] + hidden(decided) + "->" +
            kinds[static_cast<int>(bound.kind)] + hidden(bound) + " '" +
            std::string{token(member.first)} + "': ";
        options_.lowering().call_shadow->push_back(line + (decided.kind == bound.kind &&
                                                       decided.hidden == bound.hidden
                                                   ? "agree"
                                               : point ? "differs point" : "differs"));
    }

    // The receiver `x` of a call `x.f(args)`, through parentheses.
    [[nodiscard]] auto call_receiver_of(const expression& node) const -> call_receiver {
        using form = call_receiver::form;
        const auto* value = &node;
        while (value->kind == expression_kind::group && value->children.size() == 1) {
            value = &value->children.front();
        }
        if (value->kind == expression_kind::literal) return {form::literal};
        if (value->kind == expression_kind::name && value->last == value->first + 1) {
            if (token(value->first) == "this") return {form::this_object};
            if (token(value->first) == "that") return {form::that_object};
        }
        // A construction `T(...)` of a type declared here.
        if (value->kind == expression_kind::call && token(value->op) == "(" &&
            value->children.front().kind == expression_kind::name &&
            value->children.front().last == value->children.front().first + 1) {
            const auto* found = options_.scopes->lookup(token(value->first), options_.point);
            if (found != nullptr) found = options_.scopes->resolve(*found);
            if (found != nullptr) found = options_.scopes->aliased(*found);
            return found != nullptr && found->kind == scope_model::entry_kind::type
                ? call_receiver{form::constructed, found} : call_receiver{};
        }
        const auto* type = receiver_type(*value);
        if (type == nullptr) return {};
        // The object named, whose declaration the type is looked up at.
        while (value->kind != expression_kind::name && !value->children.empty()) {
            value = &value->children.front();
        }
        const auto* found = value->kind == expression_kind::name
            ? options_.scopes->lookup(token(value->first), options_.point) : nullptr;
        return {form::object, found != nullptr ? options_.scopes->resolve(*found) : nullptr, type};
    }

    // Whether `node`, the receiver of a call, is visibly of a type that is not
    // a class, which has no members: a literal, or a name declared with a
    // fundamental type, also a value template parameter.
    [[nodiscard]] auto fundamental_receiver(const expression& node) const -> bool {
        const auto* value = &node;
        while (value->kind == expression_kind::group && value->children.size() == 1) {
            value = &value->children.front();
        }
        if (value->kind == expression_kind::literal) return true;
        if (options_.scopes == nullptr) {
            // Without scopes, the name's binding: a parameter or template
            // parameter declared with a fundamental type.
            using kind = scope_model::entry_kind;
            const auto bound = value->kind == expression_kind::name &&
                    value->last == value->first + 1
                ? bound_entry(value->first) : std::nullopt;
            const auto* entry = bound ? *bound : nullptr;
            if (entry == nullptr ||
                (entry->kind != kind::parameter && entry->kind != kind::template_parameter)) {
                return false;
            }
            const auto& type = entry->type.kind == type_kind::constant &&
                    !entry->type.children.empty()
                ? entry->type.children.front() : entry->type;
            return type.kind == type_kind::fundamental;
        }
        const auto* type = receiver_type(*value);
        return type != nullptr && type->kind == type_kind::fundamental;
    }

    // The declared type, without `const`, of the object, parameter or value
    // template parameter that the receiver `node`, a name, finds, or of the
    // capture it names; through parentheses, a capture `x$`, and a
    // dereference `p*` of a pointer, the type it points to.
    [[nodiscard]] auto receiver_type(const expression& node) const -> const type_id* {
        const auto unqualified = [](const type_id& type) {
            return type.kind == type_kind::constant && !type.children.empty()
                ? &type.children.front() : &type;
        };
        if (node.kind == expression_kind::group && node.children.size() == 1) {
            return receiver_type(node.children.front());
        }
        if (node.kind == expression_kind::postfix && node.children.size() == 1) {
            if (token(node.op) == "$") return receiver_type(node.children.front());
            const auto* pointer = token(node.op) == "*" ? receiver_type(node.children.front())
                                                        : nullptr;
            return pointer == nullptr || pointer->kind != type_kind::pointer ||
                    pointer->children.empty()
                ? nullptr : unqualified(pointer->children.front());
        }
        // A member `a.m` of an object of a type declared here, `this.m` and
        // `that.m` included.
        if (options_.scopes != nullptr && node.kind == expression_kind::member &&
            token(node.op) == "." && node.children.size() == 2 &&
            node.children[1].kind == expression_kind::name &&
            node.children[1].last == node.children[1].first + 1) {
            const auto& object = node.children[0];
            const scope_model::entry* owner = nullptr;
            if (object.kind == expression_kind::name && object.last == object.first + 1 &&
                (token(object.first) == "this" || token(object.first) == "that")) {
                owner = options_.scopes->enclosing_type(options_.point);
            } else if (const auto* type = receiver_type(object);
                       type != nullptr && type->kind == type_kind::name) {
                owner = options_.scopes->lookup(type->text, options_.point);
                if (owner != nullptr) owner = options_.scopes->resolve(*owner);
            }
            const auto* member = owner == nullptr || owner->kind != scope_model::entry_kind::type
                ? nullptr : options_.scopes->member(*owner, token(node.children[1].first));
            return member == nullptr || member->kind != scope_model::entry_kind::object
                ? nullptr : unqualified(member->type);
        }
        if (options_.scopes == nullptr || node.kind != expression_kind::name ||
            node.last != node.first + 1) {
            return nullptr;
        }
        // A capture's type is that of what it copies, where its function
        // expression appears.
        if (const auto* bound = binding(node.first); bound != nullptr && bound->capture != nullptr) {
            auto outside = options_;
            outside.point = bound->outside;
            const auto& captured = bound->capture->expression;
            return tree_renderer{outside, &captured}.declared_receiver_type(captured.tree());
        }
        const auto* found = options_.scopes->lookup(token(node.first), options_.point);
        if (found != nullptr) found = options_.scopes->resolve(*found);
        using kind = scope_model::entry_kind;
        if (found == nullptr ||
            (found->kind != kind::object && found->kind != kind::parameter &&
             found->kind != kind::statement_parameter && found->kind != kind::template_parameter)) {
            return nullptr;
        }
        return unqualified(found->type);
    }

    // Whether the name `member` of `x.member(args)` is a support name or a
    // fundamental alias, which is never a member.
    [[nodiscard]] auto names_support(const expression& member) const -> bool {
        if (member.kind != expression_kind::name) return false;
        if (is_fundamental_type_keyword(token(member.first))) return member.last == member.first + 1;
        return is_support_name(token(member.first)) &&
            (member.last == member.first + 1 || token(member.first + 1) == "<");
    }

    // Whether the UFCS call `node` calls its namespace's function object for
    // `f`: the binding table's decision (`declaration_binding::function_object`)
    // for its name. Text that does not know where it is written, generated by
    // a metafunction or spelled before the program's names are bound, calls
    // none.
    [[nodiscard]] auto calls_object(const expression& node) const -> bool {
        const auto* bindings = options_.lowering().bindings;
        const auto* bound = binding(node.children.front().children[1].first);
        return bindings != nullptr && bound != nullptr && bindings->calls_function_object(*bound);
    }

    // `CPP2_UFCS(f)(x)(args)`, with `_TEMPLATE` for template arguments,
    // `_MOVE` or `_FORWARD` when `f` names a local at its last use, and
    // `_NONLOCAL` outside function bodies and in requires-expressions, where
    // it is constrained. `CPP2_UFCS_OBJECT(f)` marks a call that
    // `calls_object`, which lowering makes a call of its namespace's function
    // object for `f` or else `CPP2_UFCS_NONLOCAL(f)`.
    // A qualified name names a non-member, `x.N::f(args)`
    // is `N::f(x, args)`, unless `N::f` is a function with a `this` parameter
    // of a type this translation unit declares, or `N` is a base of the
    // enclosing type or a class and `f` is not declared here: then it is the
    // member call `x.N::f(args)`, as `this.Base::f()`.
    auto render_ufcs(const expression& node) -> std::string {
        const auto& callee = node.children.front();
        const auto& member = callee.children[1];
        auto macro = std::string{"CPP2_UFCS"};
        auto name = std::string{};
        auto object = std::string{};
        if (is_allocation(member)) {
            name = "cpp2_new<" + compact_template_arguments(member) + ">";
            object = render(callee.children[0]);
            if (object == "unique" || object == "shared") object = "cpp2::" + object;
        }
        else {
            name = render_lvalue(member);
            // A support name or fundamental alias is never a member:
            // `x.unchecked_div(y)` is `cpp2::unchecked_div(x, y)`,
            // `x.unchecked_narrow<u8>()` is `cpp2::unchecked_narrow<std::uint8_t>(x)`,
            // and `123.u8()` is `static_cast<cpp2::u8>(123)`, as `u8(123)` is.
            object = receiver(callee.children[0]);
            // `x.T()` of a type that `T(x)` converts to by `static_cast`,
            // `x.u8()`, `x.std::uintptr_t()` or `x.P()` for an alias `P`.
            if (node.children.size() == 1 && conversion_type(member)) {
                const auto type = std::string{is_fundamental_type_keyword(token(member.first)) ? "cpp2::" : ""} +
                    name;
                return "static_cast<" + type + ">(" + checked_conversion(type, callee.children[0], object) + ")";
            }
            const auto support = names_support(member);
            const auto separator = last_separator(member);
            const auto overloads = separator ? member_function_overloads(member)
                                             : receiver_kind::unknown;
            // The qualifier ends at the last `::` outside template arguments.
            auto end = std::size_t{0};
            auto depth = 0;
            for (auto index = std::size_t{0}; separator && index + 1 < name.size(); ++index) {
                if (name[index] == '<') ++depth;
                else if (name[index] == '>') --depth;
                else if (depth == 0 && name.compare(index, 2, "::") == 0) end = index;
            }
            // A class this translation unit does not declare that is the
            // receiver's declared type, whose `f` may be static.
            const auto unknown_receiver_class = overloads == receiver_kind::unknown &&
                separator &&
                qualifier_names_unknown_receiver_type(member, *separator, callee.children[0]);
            // Where the call is a member call, so is one of overloads of both kinds;
            // `x.N::template f<T>()`, since `x` may be dependent.
            if (separator && (overloads == receiver_kind::all ||
                              (overloads == receiver_kind::some && options_.member_calls) ||
                              (overloads == receiver_kind::unknown && !unknown_receiver_class &&
                               (names_base_member(member, *separator) ||
                                qualifier_names_class(member, *separator))))) {
                const auto last = name.substr(end + 2);
                if (last.find('<') != std::string::npos && !last.starts_with("template ")) {
                    name.insert(end + 2, "template ");
                }
                return (is_number(callee.children[0]) ? "(" + object + ")" : object) + "." +
                    name + "(" + call_arguments(node, false) + ")";
            }
            // Member and non-member overloads, or a class this translation unit
            // does not declare: the call tries each, as upstream. A name
            // that already has `template`, after a dependent qualifier, needs
            // it in both calls.
            if (overloads == receiver_kind::some || unknown_receiver_class) {
                const auto qualifier = name.substr(0, end);
                const auto nonlocal = options_.nonlocal || requirements_ > 0 ? "_NONLOCAL" : "";
                return (has_template_arguments(member, *separator) &&
                                !name.substr(end + 2).starts_with("template ")
                            ? ufcs_macro(callee, "CPP2_UFCS_QUALIFIED_TEMPLATE" +
                                  std::string{nonlocal}) + "((" + qualifier + "::), " +
                                  name.substr(end + 2) + ")"
                            : ufcs_macro(callee, "CPP2_UFCS" + std::string{nonlocal}) + "(" +
                                  name + ")") +
                    "(" + object + ")(" + call_arguments(node, true) + ")";
            }
            if (support || token(member.first) == "::" || separator ||
                (options_.member_calls && !calls_object(node))) {
                return (support ? "cpp2::" : "") + name + "(" + object +
                    after_object(call_arguments(node, true)) + ")";
            }
        }
        const auto decided = call_of(node);
        const auto fallbacks = decided && options_.scopes != nullptr
            ? fallback_functions(*decided, *options_.scopes) : std::vector<const scope_model::entry*>{};
        auto template_arguments = std::string{};
        if (decided && !decided->trait_arguments.empty()) {
            const auto arguments = render_cpp1_type(parse_type(template_instance("T", {}, decided->trait_arguments)),
                                                    &options_.lowering());
            template_arguments = arguments.substr(arguments.find('<'));
            name += template_arguments;
        }
        if (decided && decided->is_bounded && !fallbacks.empty()) {
            if (has_template_arguments(member)) template_arguments = name.substr(name.find('<'));
            return ufcs_macro(callee, hidden_function_name(*fallbacks.front(), *options_.scopes)) + template_arguments +
                "(" + object + after_object(call_arguments(node, true)) + ")";
        }
        if (!template_arguments.empty()) macro += "_TEMPLATE";
        else if (is_allocation(member) || has_template_arguments(member)) macro += "_TEMPLATE";
        if (macro == "CPP2_UFCS" && calls_object(node)) macro += "_OBJECT";
        else if (options_.nonlocal || requirements_ > 0) macro += "_NONLOCAL";
        else if (macro == "CPP2_UFCS" && member.last == member.first + 1) {
            if (const auto* use = last_use_at(member.first)) {
                macro += use->kind == last_use_kind::forward ? "_FORWARD" : "_MOVE";
            }
        }
        auto function = ufcs_macro(callee, std::move(macro)) + "(" + name + ")";
        // The fallback finds a namespace's function that a member hides, or a
        // trait's, through a using-declaration in a lambda that returns the
        // function; the operands are outside it, so that their temporaries
        // live to the end of the full expression.
        if (!fallbacks.empty()) {
            auto names = std::string{};
            for (const auto* fallback : fallbacks) {
                names += "using " + hidden_function_name(*fallback, *options_.scopes) + "; ";
            }
            const auto nonlocal = options_.nonlocal || requirements_ > 0;
            function = std::string{nonlocal ? "[]" : "[&]"} + "() { " + names + "return " + function + "; }()";
        }
        return function + "(" + object + ")(" + call_arguments(node, true) + ")";
    }

    // A UFCS macro, tagged with the `.` of the member access `callee` it calls.
    auto ufcs_macro(const expression& callee, std::string macro) -> std::string {
        const auto dot = token(callee.op) == "." ? node_of(callee.op, callee.op + 1, node_kind::member)
                                                 : std::nullopt;
        return lowering_detail::tag_scope{dot}.close(std::move(macro));
    }

    // The rendered arguments of call `node`, with the line breaks before the
    // first one, from the object's end if `ufcs`.
    auto call_arguments(const expression& node, bool ufcs) -> std::string {
        auto texts = render_children(node, {});
        const auto end = has_trailing_comma(node) ? node.last - 2 : node.last - 1;
        // A first argument on a later line than the call, or in UFCS than the
        // object, keeps the line breaks before it.
        auto before = std::string{};
        for (auto index = ufcs ? node.children.front().children[0].last : node.op + 1;
             index <= node.op + 1 && index < node.last; ++index) {
            before += this->leading(index);
        }
        const auto last = before.rfind('\n');
        const auto breaks = last == std::string::npos ? std::string{}
            : std::string(static_cast<std::size_t>(std::ranges::count(before, '\n')), '\n') +
                before.substr(last + 1);
        if (node.children.size() <= 1) return breaks;
        return breaks + splice(node.op + 1, end, node.children, texts) +
            line_breaks_before(end, node.last);
    }

    // `arguments`, from `call_arguments`, after the object in `f(x, args)`.
    static auto after_object(const std::string& arguments) -> std::string {
        if (arguments.empty() || arguments.find_first_not_of(" \t\n") == std::string::npos) {
            return arguments;
        }
        return "," + (arguments.starts_with('\n') ? arguments : " " + arguments);
    }

    auto render_call(const expression& node) -> std::string {
        const auto kind = call_kind_of(node);
        if (kind == call_kind::ufcs) return render_ufcs(node);
        // `decltype(x)` of a deferred local or `out` parameter is its declared type.
        if (const auto& callee = node.children.front(); node.children.size() == 2 &&
            callee.kind == expression_kind::name && callee.last == callee.first + 1 &&
            token(callee.first) == "decltype") {
            const auto& argument = node.children[1];
            if (argument.kind == expression_kind::name && argument.last == argument.first + 1) {
                auto type = type_id{};
                type.kind = type_kind::decltype_of;
                type.text = "decltype(" + std::string{token(argument.first)} + ")";
                if (auto declared = with_declared_types(type, options_);
                    declared.kind != type_kind::decltype_of) {
                    return declared.text;
                }
            }
        }
        const auto& callee = node.children.front();
        auto texts = render_children(node, [&] {
            // `(type T::x)(args)` constructs a `T::x`, written `typename T::x(args)`.
            if (callee.kind == expression_kind::group && callee.children.size() == 1 &&
                callee.children.front().kind == expression_kind::name &&
                (*tokens_)[callee.children.front().first].type_marker) {
                return render(callee.children.front());
            }
            // `l<T>(args)` calls the `operator()` template of the object `l`.
            if (holds_generic_function(callee)) {
                auto text = receiver(callee);
                return text.insert(text.find('<'), ".template operator()");
            }
            // `x.template f<T>()`, since `x` may be dependent and `f` is a member.
            if (kind == call_kind::member_template) {
                if (is_allocation(callee.children[1])) return render(callee);
                return member_object(callee.children[0]) + ".template " +
                    render(callee.children[1]);
            }
            return receiver(callee);
        }());
        // The type-id of `sizeof(*int)`, `alignof(const T)` or `typeid(*T)`.
        if (node.children.size() == 2 && node.children[1].kind == expression_kind::sequence &&
            (token(node.first) == "sizeof" || token(node.first) == "alignof" ||
             token(node.first) == "typeid")) {
            texts[1] = render_cpp1_expression_type(type_of(node.children[1]), options_.context);
        }
        // `type_of(x)` is the macro `CPP2_TYPEOF(x)`.
        auto lines = macro_lines{};
        if (texts.front() == "CPP2_TYPEOF" && texts.size() == 2) {
            texts[1] = macro_argument(texts[1], lines);
        }
        // `T(x)` of a fundamental or enumeration type is `static_cast<T>(x)`, an explicit
        // conversion that, unlike Cpp1's functional cast, never reinterprets
        // a pointer or casts away const.
        if (fundamental_conversion(node)) {
            texts[1] = checked_conversion(texts[0], node.children[1], texts[1]);
            texts[0] = "static_cast<" + texts[0] + ">";
        }
        // Cpp1 calls do not allow a trailing comma.
        if (has_trailing_comma(node)) {
            return splice(node.first, node.last - 2, node.children, texts) +
                line_breaks_before(node.last - 2, node.last) + ")" + after_macro(lines);
        }
        return verbatim(node, texts) + after_macro(lines);
    }

    // A literal, possibly grouped or negated, whose operation the compiler checks.
    [[nodiscard]] auto literal(const expression& value) const -> bool {
        const auto& written = ungrouped(*tokens_, value);
        const auto& operand = written.kind == expression_kind::prefix && token(written.first) == "-"
            ? ungrouped(*tokens_, written.children.front()) : written;
        return operand.kind == expression_kind::literal;
    }

    // The argument `text` of `value`'s conversion to `type` by `T(x)` or
    // `x.T()`: with checked arithmetic, `cpp2::checked_conversion<T>(x)`,
    // which checks a floating-point or integer value converted to an integer.
    // A literal is a constant, which the typed checks check.
    auto checked_conversion(const std::string& type, const expression& value, const std::string& text)
        -> std::string {
        if (!checks_arithmetic() || literal(value)) return text;
        return "cpp2::checked_conversion<" + type + ">(" + text + ")";
    }

    // Whether the call `node` is `T(x)` for a fundamental or pointer type `T`,
    // also a standard integer alias such as `std::size_t`, a type alias
    // declared here for any of these, a Cpp1 enumeration or alias, and one argument that is no
    // pack expansion or type; in a template argument, `int(bool)` may be a
    // function type. `T{x}` does not narrow, so it stays a braced value.
    [[nodiscard]] auto fundamental_conversion(const expression& node) const -> bool {
        if (node.children.size() != 2 || options_.type_argument || template_arguments_ > 0) {
            return false;
        }
        const auto& callee = node.children.front();
        if (token(callee.last) != "(") return false;
        const auto& argument = node.children[1];
        if (callee.kind != expression_kind::name || argument.kind == expression_kind::sequence ||
            argument.first == argument.last || token(argument.last - 1) == "...") {
            return false;
        }
        return conversion_type(callee);
    }

    // Whether the name `type` is a fundamental or pointer type, a Cpp1
    // enumeration, or a type template parameter or Cpp1 alias, which may be
    // one, that `T(x)` converts to by `static_cast` (`fundamental_conversion`);
    // for a class type the two are the same.
    [[nodiscard]] auto conversion_type(const expression& type) const -> bool {
        if (type.kind != expression_kind::name) return false;
        if (type.last == type.first + 1 && is_fundamental_type_name(token(type.first))) {
            return true;
        }
        auto name = std::string{};
        for (auto index = type.first; index < type.last; ++index) name += token(index);
        if (is_standard_integer_alias(name)) return true;
        if (options_.scopes == nullptr || !options_.point.valid()) return false;
        const auto* found = options_.scopes->lookup(raw(type), options_.point);
        if (found != nullptr) found = options_.scopes->resolve(*found);
        if (found == nullptr) {
            const auto cpp1 = options_.scopes->lookup_cpp1(raw(type), options_.point);
            return !cpp1.empty() && std::ranges::all_of(cpp1, [](const auto* entry) {
                return (entry->cpp1->kind == cpp1_model::declaration_kind::alias && !entry->cpp1->alias_template) ||
                    entry->cpp1->enumeration;
            });
        }
        if (found->kind == scope_model::entry_kind::template_parameter) return found->type.empty();
        if (found->kind != scope_model::entry_kind::type ||
            found->alias.empty()) {
            return false;
        }
        const auto aliased = unaliased(parse_type(found->alias), *options_.scopes, found->point());
        const auto* top = &aliased;
        while (top->kind == type_kind::constant && !top->children.empty()) {
            top = &top->children.front();
        }
        return top->kind == type_kind::pointer || top->kind == type_kind::fundamental ||
            (top->kind == type_kind::name && is_standard_integer_alias(top->text));
    }

    // A subscript that is not checked; a first index that begins with a
    // lambda, as a UFCS call's macro expands to, is parenthesized, since `[[`
    // begins an attribute.
    auto unchecked_subscript(const expression& node) -> std::string {
        auto texts = render_children(node, receiver(node.children.front()));
        if (texts.size() > 1 && (texts[1].starts_with('[') || texts[1].starts_with("CPP2_UFCS"))) {
            texts[1] = "(" + texts[1] + ")";
        }
        // Cpp1 subscripts do not allow a trailing comma.
        if (has_trailing_comma(node)) {
            return splice(node.first, node.last - 2, node.children, texts) +
                line_breaks_before(node.last - 2, node.last) + "]";
        }
        return verbatim(node, texts);
    }

    // A single-index subscript is bounds checked, as upstream.
    auto render_subscript(const expression& node) -> std::string {
        if (!checks(options_.lowering().checks.subscripts) || node.children.size() != 2) {
            return unchecked_subscript(node);
        }
        // `xs...[0]` indexes a pack (C++26), which is not a subscript.
        if (token(node.op - 1) == "...") return unchecked_subscript(node);
        const auto& index = node.children[1];
        // `x[xs...]` may have any number of indexes.
        if (token(index.last - 1) == "...") return unchecked_subscript(node);
        const auto literal = is_integer_literal_node(index);
        auto lines = macro_lines{};
        auto result = std::string{literal ? "CPP2_ASSERT_IN_BOUNDS_LITERAL(" : "CPP2_ASSERT_IN_BOUNDS("} +
            macro_argument(receiver(node.children.front()), lines) + ", ";
        result += macro_argument(line_breaks_before(index.first, index.first + 1) + render(index) +
                                     line_breaks_before(index.last, node.last), lines) + ")";
        return result + after_macro(lines);
    }

    [[nodiscard]] auto is_number(const expression& node) const -> bool {
        return node.kind == expression_kind::literal && node.last == node.first + 1 &&
            (*tokens_)[node.first].kind == expression_token_kind::number;
    }

    // The object of a member access; a number is parenthesized, since Cpp1
    // would lex `5.f` as one number.
    auto member_object(const expression& node) -> std::string {
        return is_number(node) ? "(" + render(node) + ")" : receiver(node);
    }

    auto render_member(const expression& node) -> std::string {
        const auto& member = node.children[1];
        if (token(node.op) == "." && is_allocation(member)) {
            auto object = render(node.children[0]);
            if (object == "unique" || object == "shared") object = "cpp2::" + object;
            return object + ".cpp2_new<" + compact_template_arguments(member) + ">";
        }
        const auto& object = node.children[0];
        // `x..f()` names a member, never a UFCS call; `x.template f<T>()` in
        // case `x` is dependent.
        if (token(node.op) == "..") {
            return member_object(object) +
                (has_template_arguments(member) ? ".template " : ".") + render(member);
        }
        // A member template of a `decltype(e)` scope takes `template`.
        if (token(node.op) == "::" && has_template_arguments(member)) {
            return render(object) + "::template " + render(member);
        }
        if (is_number(object)) {
            return member_object(object) + std::string{token(node.op)} + render(member);
        }
        return postfix_chain(node);
    }

    auto is_support_name(std::string_view name) const -> bool {
        return is_cpp2_support_name(name, options_.lowering().checks.arithmetic);
    }

    [[nodiscard]] auto is_integer_literal_node(const expression& node) const -> bool {
        return node.kind == expression_kind::literal && node.last == node.first + 1 &&
            is_integer_literal(token(node.first));
    }

    // The check of `denominator` for the division `op`, `/`, `%`, `/=` or `%=`.
    // The numerator's copy is on one line; line breaks it keeps in a raw
    // string, and the lines that the denominator's dropped line marks go
    // back, are followed by a `#line` back after the check.
    auto checked_denominator(std::string_view numerator, std::string_view op,
                             const expression& denominator, std::string_view text,
                             std::string_view space = {}) -> std::string {
        const auto literal = is_integer_literal_node(denominator);
        const auto copy = on_one_line(numerator);
        auto lines = macro_lines{std::ranges::count(copy, '\n')};
        const auto check = std::string{literal ? "CPP2_ASSERT_NOT_ZERO_LITERAL_OP"
                                               : "CPP2_ASSERT_NOT_ZERO_OP"} +
            "(CPP2_TYPEOF(" + macro_argument(copy, lines) + ")," + std::string{op} + "," +
            std::string{space} + macro_argument(std::string{text}, lines) + ")";
        return check + after_macro(lines);
    }

    // `checked_denominator` of `operand` after its operator, which `space`
    // separates from it. The check begins on the operator's line, so a
    // violation reports that line: the line breaks before a denominator on a
    // later line are inside the check, and `space` becomes " ".
    auto checked_operand(std::string_view numerator, std::string_view op, const expression& operand,
                         std::string_view text, std::string& space) -> std::string {
        if (space.find('\n') == std::string::npos) {
            return checked_denominator(numerator, op, operand, text);
        }
        auto result = checked_denominator(numerator, op, operand, text, space);
        space = " ";
        return result;
    }

    // Whether `node` is an integer literal of a signed type, possibly
    // parenthesized, which converts to either signedness without changing its value.
    [[nodiscard]] auto either_sign_literal(const expression& node) const -> bool {
        const auto& literal = ungrouped(*tokens_, node);
        return literal.kind == expression_kind::literal && literal.last == literal.first + 1 &&
            detail::integer_literal_signedness(token(literal.first)) == true;
    }

    // Whether `node` names a constant declared `==` to an integer literal, as `N: i32 == 10;`.
    [[nodiscard]] auto literal_constant(const expression& node) const -> bool {
        const auto& name = ungrouped(*tokens_, node);
        if (name.kind != expression_kind::name || options_.scopes == nullptr || !options_.point.valid()) return false;
        const auto* found = options_.scopes->lookup(raw(name), options_.point);
        return found != nullptr && options_.scopes->resolve(*found)->is_literal_constant;
    }

    // `a < b` is `cpp2::impl::cmp_less(a,b)`, which rejects mixed-sign integers (safety.md).
    // A comparison with an `either_sign_literal` is `cmp_less_literal(a,b)`, which
    // rejects only `bool` operands, and one with a `literal_constant` `N` is
    // `cmp_less_literal<decltype(N)>(a,N)`, which does so when `N` is signed.
    // `a < b <= c` evaluates each operand once, in order, and copies none:
    // `[](auto&& _0){ return [&](auto&& _1){ return [&](auto&& _2){ return
    // cmp_less(_0,_1) && cmp_less_eq(_1,_2); }; }; }(a)(b)(c)`,
    // or with `constant`, `(cmp_less(a,b) && cmp_less_eq(b,c))`.
    // Chains mixing `<` with `>`, or containing `!=`, are rendered unchanged.
    auto render_comparison_chain(const expression& node, const std::vector<std::string>& texts)
        -> std::optional<std::string> {
        if (node.children.size() < 2) return std::nullopt;
        const auto operator_text = [&](std::size_t index) {
            return binary_operator(*tokens_, node, index);
        };
        auto kinds = std::string{};
        for (auto index = std::size_t{1}; index < node.children.size(); ++index) {
            const auto kind = comparison_kind(operator_text(index));
            if (kind == '\0' || kind == 'n' || (!kinds.empty() && kinds.front() != kind)) {
                return std::nullopt;
            }
            kinds += kind;
        }
        // The literal 0 is `cpp2::impl::zero`, which a comparison category
        // compares with as the literal.
        const auto zero = [&](const expression& operand, const std::string& text) {
            return text == "0" && operand.kind == expression_kind::literal &&
                operand.last == operand.first + 1;
        };
        // `breaks` precede the right operand.
        const auto checked = [&](std::size_t index, const std::string& lhs,
                                 const std::string& rhs, const std::string& breaks) {
            const auto op = operator_text(index);
            if (op == "==" || !checks(options_.lowering().checks.comparisons)) {
                return lhs + op + breaks + rhs;
            }
            const auto literal = either_sign_literal(node.children[index - 1]) ||
                either_sign_literal(node.children[index]);
            auto constants = std::string{};
            for (const auto operand : {index - 1, index}) {
                if (literal || !literal_constant(node.children[operand])) continue;
                constants += (constants.empty() ? "decltype(" : ", decltype(") +
                    render(ungrouped(*tokens_, node.children[operand])) + ")";
            }
            auto left = lhs;
            auto right = rhs;
            if (zero(node.children[index], rhs)) right = "cpp2::impl::zero";
            else if (zero(node.children[index - 1], lhs)) left = "cpp2::impl::zero";
            return std::string{op == "<" ? "cpp2::impl::cmp_less" : op == "<=" ? "cpp2::impl::cmp_less_eq"
                : op == ">" ? "cpp2::impl::cmp_greater" : "cpp2::impl::cmp_greater_eq"} +
                (literal ? "_literal" : constants.empty() ? "" : "_literal<" + constants + ">") +
                "(" + left + "," + breaks + right + ")";
        };
        if (node.children.size() == 2) {
            if (kinds == "e" || !checks(options_.lowering().checks.comparisons)) {
                return std::nullopt;
            }
            return checked(1, texts[0], texts[1], operator_line_breaks(node, 1));
        }
        // A constant, or a requires-expression, which is not evaluated, repeats
        // the middle operands.
        if (options_.constant || requirements_ > 0) {
            auto body = std::string{};
            for (auto index = std::size_t{1}; index < node.children.size(); ++index) {
                if (!body.empty()) body += " && ";
                body += checked(index, texts[index - 1], texts[index],
                                operator_line_breaks(node, index));
            }
            return "(" + body + ")";
        }
        // A literal operand is compared as itself: `0`, or a constant the compiler
        // knows is non-negative.
        const auto literal = [&](std::size_t index) {
            return either_sign_literal(node.children[index]);
        };
        // Each operand is the argument of a call that the call before it, which
        // returns the next lambda, is sequenced before.
        // The line breaks before each operand are in the calls.
        auto lambdas = std::string{};
        auto calls = std::string{};
        auto ends = std::string{};
        auto breaks = std::string{};
        for (auto index = std::size_t{0}; index < node.children.size(); ++index) {
            if (index > 0) breaks += operator_line_breaks(node, index);
            if (literal(index)) continue;
            lambdas += std::string{calls.empty() ? "[]" : "[&]"} + "(auto&& _" +
                std::to_string(index) + "){ return ";
            calls += "(" + breaks + texts[index] + ")";
            breaks.clear();
            ends += "; }";
        }
        if (calls.empty()) {
            lambdas = "[]{ return ";
            calls = "()";
            ends = "; }";
        }
        calls += breaks;
        const auto operand = [&](std::size_t index) {
            return literal(index) ? texts[index] : "_" + std::to_string(index);
        };
        auto body = std::string{};
        for (auto index = std::size_t{1}; index < node.children.size(); ++index) {
            if (!body.empty()) body += " && ";
            body += checked(index, operand(index - 1), operand(index), {});
        }
        return lambdas + body + ends + calls;
    }

    // A fold that shares a call's parentheses, `f(xs + ...)`, gets its own.
    // In a fold over `/`, `%`, `/=` or `%=` the operand after `...` is a
    // `fold_divisor`, which the division checks, and `(... / xs)` begins with
    // `no_dividend`, which the first element replaces unchecked. In a fold
    // over an assignment, the operand of a unary fold and the left one of a
    // binary fold are assigned to, so they are not moved from.
    auto render_fold(const expression& node) -> std::string {
        const auto& last = node.children.back();
        auto folded = std::string{};
        for (auto at = last.first > node.op ? node.op + 1 : last.last;
             at < (last.first > node.op ? last.first : node.op); ++at) {
            folded += token(at);
        }
        const auto assigns = folded.ends_with('=') && folded != "==" && folded != "!=" &&
            folded != "<=" && folded != ">=";
        auto texts = std::vector<std::string>{};
        for (const auto& child : node.children) {
            texts.push_back(assigns && &child == &node.children.front() ? render_lvalue(child)
                                                                         : render(child));
        }
        const auto op = token(node.op + 1);
        const auto divides = node.children.back().first > node.op &&
            (op == "/" || op == "%" || op == "/=" || op == "%=") &&
            checks(options_.lowering().checks.division_by_zero) && !options_.constant;
        if (divides) texts.back() = "cpp2::impl::fold_divisor(" + texts.back() + ")";
        // The operands of a comma fold that do not give its value, all of them
        // when the value is discarded, are cast to `void`, so that none is an
        // unused result.
        if (&node == discarded_fold_) {
            for (auto& text : texts) text = "static_cast<void>(" + text + ")";
        }
        else if (texts.size() == 2 && folds_comma(node)) {
            texts.front() = "static_cast<void>(" + texts.front() + ")";
        }
        auto text = verbatim(node, texts);
        if (token(node.first) != "(") text = "(" + text + ")";
        if (divides && node.children.size() == 1) {
            text.insert(1, "cpp2::impl::no_dividend{} " + std::string{op} + " ");
        }
        return text;
    }

    // `a + b - c` is `cpp2::checked_sub(cpp2::checked_add(a, b), c)`, folding
    // from the left, and `/` and `%` are `cpp2::checked_div` and
    // `cpp2::checked_mod`, which check `MIN / -1`, around the division check.
    // The helpers check integer operands and apply the plain operator to
    // others. A chain of literals alone is a constant and is left unchanged.
    auto render_checked_arithmetic(const expression& node, const std::vector<std::string>& texts)
        -> std::optional<std::string> {
        const auto level = binary_operator(*tokens_, node, 1);
        if (level != "+" && level != "-" && level != "*" && level != "/" && level != "%") {
            return std::nullopt;
        }
        if (std::all_of(node.children.begin(), node.children.end(), [](const expression& child) {
                return child.kind == expression_kind::literal;
            })) {
            return std::nullopt;
        }
        auto result = texts.front();
        for (auto index = std::size_t{1}; index < node.children.size(); ++index) {
            const auto op = binary_operator(*tokens_, node, index);
            const auto& operand = node.children[index];
            auto text = texts[index];
            auto space = leading(operand.first);
            const auto spaced = space;
            if ((op == "/" || op == "%") && checks(options_.lowering().checks.division_by_zero) &&
                !options_.constant) {
                text = checked_operand(result, op, operand, text, space);
            }
            // The helper's name stands for the operator.
            result = tagged_token(node.children[index - 1].last, op == "+" ? "cpp2::checked_add" : op == "-"
                ? "cpp2::checked_sub" : op == "*" ? "cpp2::checked_mul"
                : op == "/" ? "cpp2::checked_div" : "cpp2::checked_mod") + "(" + result + ", " +
                (space == spaced ? operator_line_breaks(node, index)
                                 : line_breaks(leading(node.children[index - 1].last))) +
                text + ")";
        }
        return result;
    }

    // `a << b >> c` is `cpp2::checked_shift(cpp2::checked_shift(a) << b) >> c`:
    // the helper checks the count of a shift of an integer and passes any
    // other operand, such as a stream, to the operator. A literal count is
    // left to the compiler, which reports one out of range.
    auto render_checked_shift(const expression& node, const std::vector<std::string>& texts)
        -> std::optional<std::string> {
        const auto level = binary_operator(*tokens_, node, 1);
        if (level != "<<" && level != ">>") return std::nullopt;
        auto result = texts.front();
        auto checked = false;
        for (auto index = std::size_t{1}; index < node.children.size(); ++index) {
            const auto op = node.children[index - 1].last;
            const auto count = literal(node.children[index]);
            checked = checked || !count;
            result = (count ? result : "cpp2::checked_shift(" + result + ")") + leading(op) +
                splice(op, node.children[index].last, node.children, texts);
        }
        if (!checked) return std::nullopt;
        return result;
    }

    auto render_binary(const expression& node) -> std::string {
        auto texts = render_children(node);
        if (auto chain = render_comparison_chain(node, texts)) return *std::move(chain);
        if (checks_arithmetic() && !expands(node)) {
            if (auto chain = render_checked_arithmetic(node, texts)) return *std::move(chain);
            if (auto chain = render_checked_shift(node, texts)) return *std::move(chain);
        }
        if (checks(options_.lowering().checks.division_by_zero) && !options_.constant) {
            // The numerator is everything before the operator: `a * b / c` divides `a * b`.
            auto numerator = texts.front();
            auto result = texts.front();
            auto divides = false;
            for (auto index = std::size_t{1}; index < node.children.size(); ++index) {
                const auto& operand = node.children[index];
                const auto op = token(node.children[index - 1].last);
                auto space = leading(operand.first);
                auto text = texts[index];
                if (op == "/" || op == "%") {
                    text = checked_operand(numerator, op, operand, text, space);
                    divides = true;
                }
                result += leading(node.children[index - 1].last) + std::string{op} + space + text;
                numerator += " " + std::string{op} + " " + texts[index];
            }
            if (divides) return result;
        }
        return verbatim(node, texts);
    }

    auto render_assignment(const expression& node) -> std::string {
        const auto& target = node.children[0];
        const auto& value = node.children[1];
        // `>>=` is spelled by three tokens.
        const auto op = binary_operator(*tokens_, node, 1);
        // A target in grouping parentheses, `(x) = v`, is the name.
        const auto* named = &target;
        while (named->kind == expression_kind::group && named->children.size() == 1) {
            named = &named->children.front();
        }
        if (op == "=" && named->kind == expression_kind::name && named->last == named->first + 1) {
            const auto& target = *named;
            // `_ = value`, as a loop's `next` clause, discards `value`.
            if (token(target.first) == "_") {
                discarded_fold_ = comma_fold(value);
                return "static_cast<void>(" + render(value) + ")";
            }
            if (const auto* parameter = wrapped(token(target.first))) {
                const auto name = tagged_name(target.first, cpp1_identifier(token(target.first)));
                auto text = render(value);
                const auto reassigned = !parameter->out && !constructs(target.first);
                // `x = ()` default-constructs rather than copying a temporary.
                if (!reassigned && value.kind == expression_kind::group && value.children.empty()) {
                    return name + ".construct()";
                }
                // A later `(x)` assigns as any other target's does,
                // `cpp2::impl::assign_one(x.value(), x)`.
                if (reassigned && value.kind == expression_kind::group && !is_list_value(value) &&
                    !is_literal_value(*tokens_, value, options_.scopes, options_.point)) {
                    return "cpp2::impl::assign_one(" + name + ".value(), " +
                        operator_line_breaks(node, 1) + inner(value) + ")";
                }
                // One value `x` or `(x)` that may be a `T` constructs as
                // `x: T = x` does, `cpp2::impl::braced<T>(x)`.
                if (!reassigned && !parameter->type.empty() && parameter->entry != nullptr &&
                    initializes_through_braced(parameter->entry->type, *tokens_, value,
                                               options_.scopes, options_.point)) {
                    if (value.kind == expression_kind::group) {
                        text = lowering_detail::retagged(text, text.substr(1, text.size() - 2), 1);
                    }
                    return name + ".construct_from([&]{ return " +
                        operator_line_breaks(node, 1) + "cpp2::impl::braced<" + parameter->type +
                        ">(" + text + "); })";
                }
                // A list, a constant and a value of arithmetic type are converted
                // before they are forwarded, so a constant such as `42` or
                // `sizeof(T)` does not narrow, also to a type parameter, and a list
                // initializes an aggregate; a list or constant constructs the
                // object from a returned prvalue and another single value
                // initializes it in place, either of which needs no copy or move
                // constructor.
                const auto constant = !reassigned && !parameter->type.empty() &&
                    !is_arithmetic_type(parameter->type) && is_literal_value(*tokens_, value, options_.scopes, options_.point);
                if (!parameter->type.empty() && (value.kind == expression_kind::group || constant ||
                        (is_arithmetic_type(parameter->type) && !reassigned))) {
                    text = "std::type_identity_t<" +
                        parameter->type + ">{" +
                        (value.kind == expression_kind::group
                             ? lowering_detail::retagged(text, text.substr(1, text.size() - 2), 1)
                             : text) + "}";
                }
                // The value keeps the line breaks before it.
                text = operator_line_breaks(node, 1) + text;
                if (!reassigned && !parameter->type.empty() &&
                    (value.kind == expression_kind::group || constant)) {
                    return name + ".construct_from([&]{ return " + text + "; })";
                }
                return name +
                    (reassigned ? ".value() = " + text : ".construct(" + text + ")");
            }
        }
        auto texts = std::vector<std::string>{render_lvalue(target), render(value)};
        if (checks(options_.lowering().checks.division_by_zero) && (op == "/=" || op == "%=")) {
            texts[1] = checked_denominator(texts[0], op, value, texts[1]);
        }
        if (checks_arithmetic() && (op == "+=" || op == "-=" || op == "*=" || op == "/=" || op == "%=" ||
                                    op == "<<=" || op == ">>=")) {
            return tagged_token(node.op, op == "+=" ? "cpp2::checked_add_assign" : op == "-="
                ? "cpp2::checked_sub_assign" : op == "*=" ? "cpp2::checked_mul_assign"
                : op == "/=" ? "cpp2::checked_div_assign" : op == "%=" ? "cpp2::checked_mod_assign"
                : op == "<<=" ? "cpp2::checked_shl_assign" : "cpp2::checked_shr_assign") + "(" +
                texts[0] + ", " + texts[1] + ")";
        }
        // An assignment from a list, `v = (1, 2)`, `v = ()` or `v = ((1, 2))`, to
        // any target assigns a value of the target's type, `CPP2_TYPEOF(v){1, 2}`,
        // and `v = ()` is `cpp2::impl::assign_default(v)`, so `()` assigns the
        // default value rather than what `{}` converts to,
        // except that a target declared with a Cpp2 type without an assignment
        // from itself takes the braced list `{1, 2}` by a converting assignment.
        // One value, `v = (x)`, is `cpp2::impl::assign_one(v, x)`, and a constant
        // assigned to a target not declared with a Cpp2 type `{x}`, whose
        // narrowing checks its value. `v: T = (1, 2)` is a declaration. The
        // copy of the target in `CPP2_TYPEOF` is on one line.
        if (op == "=" && value.kind == expression_kind::group &&
            (target.first == 0 || token(target.first - 1) != ":")) {
            const auto* type = target_cpp2_type(target);
            if (is_list_value(value)) {
                if ((type == nullptr || assigned_from_itself(*type)) &&
                    inner(value).find_first_not_of(" \t\n") == std::string::npos) {
                    return "cpp2::impl::assign_default(" + texts[0] + ")";
                }
                const auto copy = on_one_line(texts[0]);
                auto lines = macro_lines{std::ranges::count(copy, '\n')};
                texts[1] = type == nullptr || assigned_from_itself(*type)
                    ? "CPP2_TYPEOF(" + macro_argument(copy, lines) + ")" + after_macro(lines) +
                        "{" + inner(value) + "}"
                    : "{ " + inner(value) + " }";
            }
            else if (type != nullptr ||
                     !is_literal_value(*tokens_, value, options_.scopes, options_.point)) {
                return "cpp2::impl::assign_one(" + texts[0] + ", " + inner(value) + ")";
            }
            else {
                texts[1] = "{ " + inner(value) + " }";
            }
        }
        return verbatim(node, texts);
    }

    // The Cpp2 type, named directly or by an alias, that `target`, a name,
    // `this.name` or `this`, is declared with.
    [[nodiscard]] auto target_cpp2_type(const expression& target) const
        -> const scope_model::entry* {
        if (options_.scopes == nullptr || !options_.point.valid()) return nullptr;
        const auto& scopes = *options_.scopes;
        if (target.kind == expression_kind::name && target.last == target.first + 1 &&
            token(target.first) == "this") {
            const auto* type = scopes.enclosing_type(options_.point);
            return type == nullptr ? nullptr
                                   : cpp2_type(parse_type(type->name), type->point());
        }
        const auto* found = assigned_object(target);
        return found == nullptr ? nullptr : cpp2_type(found->type, found->point());
    }

    // The object or parameter `target`, a name or `this.name`, declares, other
    // than a `forward` parameter, whose type may be deduced as a reference.
    [[nodiscard]] auto assigned_object(const expression& target) const
        -> const scope_model::entry* {
        if (options_.scopes == nullptr || !options_.point.valid()) return nullptr;
        const auto& scopes = *options_.scopes;
        const auto single = [](const expression& node) {
            return node.kind == expression_kind::name && node.last == node.first + 1;
        };
        const auto* found = static_cast<const scope_model::entry*>(nullptr);
        if (single(target) && token(target.first) != "this") {
            found = scopes.lookup(std::string{token(target.first)}, options_.point);
        }
        else if (target.kind == expression_kind::member && token(target.op) == "." &&
                 target.children.size() == 2 && single(target.children[0]) &&
                 token(target.children[0].first) == "this" && single(target.children[1])) {
            if (const auto* type = scopes.enclosing_type(options_.point)) {
                found = scopes.member(*type, token(target.children[1].first));
            }
        }
        if (found != nullptr) found = scopes.resolve(*found);
        if (found == nullptr || (found->kind != scope_model::entry_kind::object &&
                                 found->kind != scope_model::entry_kind::parameter) ||
            (found->declared_parameter != nullptr &&
             found->declared_parameter->passing == passing_style::forward)) {
            return nullptr;
        }
        return found;
    }

    // The Cpp2 type that `declared`, a type named at `at`, names directly or by
    // an alias.
    [[nodiscard]] auto cpp2_type(const type_id& declared, scope_point at) const
        -> const scope_model::entry* {
        const auto& scopes = *options_.scopes;
        auto type = declared;
        auto point = at;
        auto followed = chain<const scope_model::entry*>{};
        while (true) {
            if (type.kind != type_kind::name || type.components.empty()) return nullptr;
            auto name = std::string{type.is_global ? "::" : ""};
            for (auto index = std::size_t{0}; index < type.components.size(); ++index) {
                if (index + 1 < type.components.size() && type.components[index].has_arguments) {
                    return nullptr;
                }
                if (index != 0) name += "::";
                name += type.components[index].identifier;
            }
            const auto* named = scopes.lookup(name, point);
            if (named != nullptr) named = scopes.resolve(*named);
            if (named == nullptr || named->kind != scope_model::entry_kind::type) return nullptr;
            if (named->alias.empty()) return named;
            if (!followed.add(named)) return nullptr;
            type = parse_type(named->alias);
            point = named->point();
        }
    }

    // Whether the Cpp2 type `type` has an assignment from itself: an
    // `operator=` that takes `that`, other than a move constructor, or none.
    [[nodiscard]] auto assigned_from_itself(const scope_model::entry& type) const -> bool {
        const auto& scopes = *options_.scopes;
        const auto* assignment = scopes.member(type, "operator=");
        if (assignment == nullptr) return true;
        const auto passing = [&](const auto* overload, std::string_view name) {
            const auto* parameter = scopes.parameter_of(overload->symbol, name);
            return parameter == nullptr || parameter->declared_parameter == nullptr
                ? std::optional<passing_style>{}
                : parameter->declared_parameter->passing;
        };
        for (const auto* overload : scopes.overloads(*assignment)) {
            // `(out this, move that)` is only a move constructor.
            const auto that = passing(overload, "that");
            if (that && (that != passing_style::move ||
                         passing(overload, "this") != passing_style::out)) {
                return true;
            }
        }
        return false;
    }

    // A list `(a, b)`, `()` or `(xs...)`, or a group holding one, `((a, b))`.
    [[nodiscard]] auto is_list_value(const expression& value) const -> bool {
        return is_list_group(*tokens_, value) ||
            (value.kind == expression_kind::group && is_list_value(value.children.front()));
    }
};

}

auto render_cpp1_expression(std::string_view text, cpp1_expression_options options) -> std::string {
    const auto& experiments = options.lowering().experiments;
    auto parsed = parsed_expression{std::string{text}, experiments.enabled("try-operator"),
                                    experiments.enabled("comprehension")};
    return render_cpp1_expression(parsed, std::move(options));
}

auto render_cpp1_type_expression(const type_id& type, cpp1_expression_options options)
    -> std::string {
    const auto& experiments = options.lowering().experiments;
    const auto written = type.written() ? std::optional{type.span.begin} : std::nullopt;
    auto parsed = parsed_expression{type.text, experiments.enabled("try-operator"),
                                    experiments.enabled("comprehension"), written};
    return render_cpp1_expression(parsed, std::move(options));
}

namespace {

// `options` without the wrapped parameters that do not apply to `expression`.
auto applicable(const parsed_expression& expression, cpp1_expression_options options)
    -> cpp1_expression_options {
    // A wrapped declaration the text does not name, or hidden by another of the
    // same name, does not apply. A string literal or a function expression may
    // name any through an interpolation or a capture.
    const auto& tokens = expression.tree().tokens;
    auto named = std::set<std::string, std::less<>>{};
    auto opaque = false;
    for (const auto& token : tokens) {
        opaque = opaque || token.kind == expression_token_kind::string ||
            token.text.starts_with("__cpp2_function_expression_");
        if (token.kind == expression_token_kind::identifier) named.emplace(token.text);
    }
    options.wrapped_parameters = options.wrapped_parameters.applied(
        opaque ? std::nullopt : std::optional{std::move(named)}, options.scopes, options.point);
    return options;
}

}

auto render_cpp1_expression(const parsed_expression& expression, cpp1_expression_options options)
    -> std::string {
    auto* held_roots = std::exchange(options.held_roots, nullptr);
    const auto applied = applicable(expression, std::move(options));
    if (held_roots != nullptr) {
        return tree_renderer{applied, &expression}.render_held(
            expression.tree(), applied.held_roots_name, *held_roots);
    }
    return tree_renderer{applied, &expression}.render_parsed(expression.tree());
}

auto render_cpp1_expression_items(const parsed_expression& expression,
                                  cpp1_expression_options options) -> std::vector<std::string> {
    const auto applied = applicable(expression, std::move(options));
    return tree_renderer{applied, &expression}.render_items(expression.tree());
}

auto render_cpp1_condition(const parsed_expression& condition, cpp1_expression_options options,
                           std::string_view name) -> std::vector<cpp1_condition_operand> {
    const auto applied = applicable(condition, std::move(options));
    return tree_renderer{applied, &condition}.render_condition(condition.tree(), name);
}

auto render_cpp1_let_else(const parsed_expression& initializer, cpp1_expression_options options,
                          std::string_view name) -> cpp1_condition_operand {
    const auto applied = applicable(initializer, std::move(options));
    return tree_renderer{applied, &initializer}.render_let_else(initializer.tree(), name);
}

namespace {

// Marks the arguments in `type`, named at `point`, that are `parenthesized`.
auto mark_parenthesized(type_id& type, const scope_model& scopes, scope_point point) -> void {
    for (auto& component : type.components) {
        for (std::size_t index = 0; index < component.arguments.size(); ++index) {
            auto& argument = component.arguments[index];
            argument.parenthesized = &component == &type.components.back() &&
                parenthesizes_argument(type, index, scopes, point);
            mark_parenthesized(argument, scopes, point);
        }
    }
    for (auto& child : type.children) mark_parenthesized(child, scopes, point);
}

// Adds to `types` the qualified names in the template arguments of `type` that
// lookup at `point` finds to be types, as `inner::deep` in `box<inner::deep>`.
auto add_argument_types(const type_id& type, const scope_model& scopes, scope_point point,
                        std::vector<std::string>& types) -> void {
    for (const auto& component : type.components) {
        for (const auto& argument : component.arguments) {
            if (argument.kind == type_kind::name && !argument.is_global &&
                argument.components.size() > 1) {
                auto name = std::string{};
                for (const auto& part : argument.components) {
                    name += (name.empty() ? "" : "::") + part.identifier;
                }
                const auto* found = scopes.lookup(name, point);
                if (found != nullptr) found = scopes.resolve(*found);
                if (found != nullptr && found->kind == scope_model::entry_kind::type) {
                    types.push_back(std::move(name));
                }
            }
            add_argument_types(argument, scopes, point, types);
        }
    }
    for (const auto& child : type.children) add_argument_types(child, scopes, point, types);
}

}

namespace {

// `type`, parsed from tokens `first` to `last`, with its dependent names marked.
auto mark_dependent(type_id type, const std::vector<expression_token>& tokens, std::size_t first,
                    std::size_t last, const scope_model* scopes, scope_point point,
                    std::vector<std::string> parameters) -> type_id {
    // The function template parameters named, which make a function type's
    // parameter `T const&`, as in the function's own declarations.
    auto function_parameters = std::vector<std::string>{};
    for (auto index = first; scopes != nullptr && index < last; ++index) {
        const auto& value = tokens[index];
        if (value.kind != expression_token_kind::identifier) continue;
        const auto* found = scopes->lookup(value.text, point);
        if (is_dependent_entry(found, *scopes)) {
            parameters.push_back(value.text);
        }
        if (found != nullptr && scopes->is_function_template_parameter(*found)) {
            function_parameters.push_back(value.text);
        }
    }
    auto types = std::vector<std::string>{};
    if (scopes != nullptr) {
        add_argument_types(type, *scopes, point, types);
        mark_parenthesized(type, *scopes, point);
    }
    mark_dependent_names(type, parameters, types);
    mark_dependent_function_parameters(type, function_parameters);
    return type;
}

}

auto parse_dependent_type(const std::vector<expression_token>& tokens, std::size_t first,
                          std::size_t last, const scope_model* scopes, scope_point point,
                          std::vector<std::string> parameters, type_parse_options type_options)
    -> type_id {
    return mark_dependent(parse_type(tokens, first, last, type_options), tokens, first, last,
                          scopes, point, std::move(parameters));
}

auto parse_dependent_type(std::string_view text, const scope_model* scopes, scope_point point,
                          std::vector<std::string> parameters, type_parse_options type_options,
                          source_span span) -> type_id {
    const auto parsed = parse_expression_text(text);
    return mark_dependent(parse_type(text, span, type_options), parsed.tokens, 0,
                          parsed.tokens.size(), scopes, point, std::move(parameters));
}

namespace {

// The declared type of the deferred local or `out` parameter `found`, if it is one.
auto wrapped_type(const scope_model::entry& found) -> const type_id* {
    const auto* parameter = found.declared_parameter;
    const auto out = found.kind == scope_model::entry_kind::parameter && parameter != nullptr &&
        parameter->passing == passing_style::out && parameter->name != "this";
    const auto* statement = found.declaring_statement;
    const auto deferred = found.kind == scope_model::entry_kind::object && statement != nullptr &&
        statement->is<statement::declaration_form>() &&
        statement->as<statement::declaration_form>().declaration &&
        !statement->as<statement::declaration_form>().declaration->is_alias &&
        statement->as<statement::declaration_form>().declaration->initializer.empty();
    return (out || deferred) && !found.type.is_wildcard() ? &found.type : nullptr;
}

// `decltype(name)` and the rest of `text` after it, such as `::value_type`.
auto decltype_operand(std::string_view text) -> std::optional<std::pair<std::string, std::string>> {
    const auto parsed = parse_expression_text(text);
    const auto& tokens = parsed.tokens;
    if (tokens.size() < 4 || (tokens[0].text != "decltype" && tokens[0].text != "type_of") ||
        tokens[1].text != "(" || tokens[2].kind != expression_token_kind::identifier ||
        tokens[3].text != ")" || (tokens.size() > 4 && tokens[4].text != "::")) {
        return std::nullopt;
    }
    const auto close = text.find(')');
    return std::pair{tokens[2].text, std::string{text.substr(close + 1)}};
}

// The base, declared here, of a type in a template at `point` or of a type
// enclosing it, that declares the nested type `name`, or with `value` the
// static data member `name`, which lookup does not find, since Cpp1 does not
// look into a dependent base.
auto dependent_base_declaring(const scope_model& scopes, scope_point point,
                              std::string_view name, bool value) -> const type_id* {
    // Lookup finds a member of a base, as in Cpp2.
    const auto* found = scopes.lookup(name, point);
    if (found != nullptr && !value) return nullptr;
    for (const auto* type = scopes.enclosing_type(point); type != nullptr;
         type = scopes.enclosing_type(type->point())) {
        if (type->bases.empty()) continue;
        auto in_template = false;
        for (const auto* outer = type; outer != nullptr && !in_template;
             outer = scopes.enclosing_type(outer->point())) {
            in_template = outer->is_template;
        }
        if (!in_template) return nullptr;
        for (const auto& base : type->bases) {
            const auto at = type->point();
            const auto* member = value ? scopes.base_member(base, name, at) : nullptr;
            if (value ? member != nullptr && (found == nullptr || found == member) &&
                            member->kind == scope_model::entry_kind::object &&
                            member->is_static_or_alias
                      : scopes.base_nested_type(base, name, at) != nullptr) {
                return &base;
            }
        }
    }
    return nullptr;
}

// `followed`: the locals whose types are being rendered, as `x` in
// `decltype(x)`; one that leads back to itself keeps its `decltype`.
auto declared_types(type_id type,
                    const wrapped_parameter_list& wrapped,
                    const scope_model* scopes, scope_point point,
                    const lowering_context* context, chain<const scope_model::entry*>& followed) -> type_id {
    const auto operand = type.kind == type_kind::decltype_of || type.kind == type_kind::cpp1
        ? decltype_operand(type.text) : std::nullopt;
    if (operand) {
        const auto& [name, rest] = *operand;
        auto declared = std::string{};
        if (scopes != nullptr && point.valid()) {
            // A name `x` finds where the type is written.
            const auto* found = scopes->lookup(name, point);
            const auto step = chain<const scope_model::entry*>::step{followed, found};
            const auto* declared_type = found == nullptr || !step.entered() ? nullptr : wrapped_type(*found);
            if (declared_type != nullptr) {
                declared = render_cpp1_type(declared_types(*declared_type, {}, scopes,
                                                           found->point(), context, followed),
                                            context);
            }
        }
        else {
            const auto* found = wrapped.find(name);
            if (found != nullptr && found->type != "auto") declared = found->type;
        }
        if (declared.empty()) return type;
        auto result = type_id{};
        result.kind = type_kind::cpp1;
        result.text = rest.empty() ? declared : "typename " + declared + rest;
        result.span = type.span;
        return result;
    }
    for (auto& child : type.children) {
        child = declared_types(std::move(child), wrapped, scopes, point, context, followed);
    }
    for (auto& component : type.components) {
        for (auto& argument : component.arguments) {
            argument = declared_types(std::move(argument), wrapped, scopes, point, context, followed);
        }
    }
    return type;
}

}

auto with_declared_types(type_id type, const cpp1_expression_options& options) -> type_id {
    if (options.scopes != nullptr && options.point.valid()) {
        qualify_dependent_types(type, *options.scopes, options.point, options.context,
                                     !options.qualifying);
    }
    auto followed = chain<const scope_model::entry*>{};
    return declared_types(std::move(type), options.wrapped_parameters, options.scopes,
                          options.point, options.context, followed);
}

auto type_expression_options(const type_id& type, const lowering_context* context)
    -> cpp1_expression_options {
    auto options = cpp1_expression_options{};
    options.context = context;
    options.nonlocal = true;
    // In a template, a call is not a lambda, which would differ between the
    // template's declarations.
    const auto* names = context_or_default(context).names;
    options.member_calls = type.kind == type_kind::decltype_of || !type.dependent_names.empty() ||
        (names != nullptr && type.written() &&
         names->scopes().in_template(names->scopes().at(type.span.begin)));
    options.constant = true;
    options.type_argument = type.kind == type_kind::expression;
    options.type_operators = type.type_operators;
    options.dependent_names = type.dependent_names;
    return options;
}

auto names_trait_member(const type_id& name, const scope_model& scopes, scope_point point) -> bool {
    return scopes.has_traits() && (!scopes.associated_types(name, point).empty() ||
                                   scopes.static_trait_function(name, point));
}

auto qualify_dependent_types(type_id& type, const scope_model& scopes, scope_point point,
                                  const lowering_context* context, bool expressions) -> void {
    // An expression that names a nested type or static data member of a
    // dependent base, or an associated type, renders as Cpp1 at `point`, which qualifies it; its
    // rendering qualifies its own types without rendering them again.
    if (type.kind == type_kind::expression || type.kind == type_kind::decltype_of) {
        if (!expressions) return;
        const auto parsed = parse_expression_text(type.text);
        const auto names_associated = [&](std::size_t index) {
            return scopes.has_traits() && index + 2 < parsed.tokens.size() &&
                parsed.tokens[index + 1].text == "::" &&
                names_trait_member(parse_type(parsed.tokens[index].text + "::" +
                                              parsed.tokens[index + 2].text), scopes, point);
        };
        for (std::size_t index = 0; index < parsed.tokens.size(); ++index) {
            const auto& token = parsed.tokens[index];
            const auto previous = index == 0 ? std::string_view{} : parsed.tokens[index - 1].text;
            if (token.kind != expression_token_kind::identifier || previous == "." ||
                previous == ".." || previous == "::" ||
                (dependent_base_declaring(scopes, point, token.text) == nullptr &&
                 dependent_base_declaring(scopes, point, token.text, true) == nullptr &&
                 !names_associated(index))) {
                continue;
            }
            auto options = type_expression_options(type, context);
            options.scopes = &scopes;
            options.point = point;
            options.qualifying = true;
            type.text = render_cpp1_type_expression(type, options);
            type.kind = type_kind::cpp1;
            return;
        }
        return;
    }
    if (type.kind == type_kind::name && !type.is_global && !type.components.empty()) {
        const auto& name = type.components.front().identifier;
        if (const auto* base = dependent_base_declaring(scopes, point, name)) {
            auto scope = *base;
            scope.components.push_back({name, {}, false, false});
            qualify_name(type, name, scope, true);
        }
        else if (const auto function = scopes.static_trait_function(type, point)) {
            auto instance = parse_type(template_instance(function->name, {}, function->arguments));
            std::ranges::move(type.components.back().arguments,
                              std::back_inserter(instance.components.back().arguments));
            type.components = std::move(instance.components);
            type.is_global = true;
            type.is_dependent = false;
            type.dependent_scope = false;
        }
        else if (const auto associated = scopes.associated_types(type, point); !associated.empty()) {
            type.is_dependent = type.is_dependent && associated.size() + 1 < type.components.size();
            type.dependent_scope = type.dependent_scope && associated.size() + 1 < type.components.size();
            auto argument = type_id{};
            argument.kind = type_kind::name;
            argument.components.push_back(std::move(type.components.front()));
            for (const auto& value : associated) {
                auto instance = parse_type(template_instance(value.trait.name + "_" + value.name, {},
                                                             value.trait.arguments));
                auto& arguments = instance.components.back().arguments;
                arguments.insert(arguments.begin(), std::move(argument));
                instance.components.back().has_arguments = true;
                argument = std::move(instance);
            }
            const auto rest = type.components.begin() + static_cast<std::ptrdiff_t>(associated.size()) + 1;
            argument.components.insert(argument.components.end(), std::make_move_iterator(rest),
                                       std::make_move_iterator(type.components.end()));
            type.components = std::move(argument.components);
            type.is_global = true;
        }
    }
    for (auto& child : type.children) {
        qualify_dependent_types(child, scopes, point, context, expressions);
    }
    for (auto& component : type.components) {
        for (auto& argument : component.arguments) {
            // A value argument written as a name, `k` in `std::array<int, k>`.
            const auto* base = argument.kind == type_kind::name && !argument.is_global &&
                    argument.components.size() == 1 && !argument.components.front().has_arguments
                ? dependent_base_declaring(scopes, point, argument.components.front().identifier,
                                           true)
                : nullptr;
            if (base != nullptr) {
                argument.text = render_cpp1_expression_type(*base, context) + "::" +
                    cpp1_identifier(argument.components.front().identifier);
                argument.kind = type_kind::cpp1;
                argument.components.clear();
                continue;
            }
            qualify_dependent_types(argument, scopes, point, context, expressions);
        }
    }
}

auto with_body_expressions(type_id type, const cpp1_expression_options& options) -> type_id {
    if (type.kind == type_kind::decltype_of || type.kind == type_kind::expression) {
        auto body = options;
        body.member_calls = false;
        body.constant = true;
        body.type_argument = type.kind == type_kind::expression;
        body.type_operators = body.type_operators || type.type_operators;
        body.dependent_names = type.dependent_names;
        auto result = type_id{};
        result.kind = type_kind::cpp1;
        result.text = render_cpp1_type_expression(type, body);
        result.span = type.span;
        return result;
    }
    for (auto& child : type.children) child = with_body_expressions(std::move(child), options);
    for (auto& component : type.components) {
        for (std::size_t index = 0; index < component.arguments.size(); ++index) {
            auto& argument = component.arguments[index];
            const auto parenthesized = argument.parenthesized ||
                (&component == &type.components.back() &&
                 parenthesizes_argument(type, index, options.context));
            argument = with_body_expressions(std::move(argument), options);
            if (parenthesized) argument.text = "(" + argument.text + ")";
        }
    }
    return type;
}

auto read_interpolations(std::string_view literal) -> std::vector<interpolation> {
    auto result = std::vector<interpolation>{};
    const auto raw = literal.starts_with("$R\"");
    for (const auto& [open, close] : detail::scan_interpolations(literal).parts) {
        const auto text = raw ? std::string{literal.substr(open + 1, close - open - 1)}
                              : unescape_interpolation(literal, open + 1, close);
        const auto [expression, format] = detail::split_interpolation(text);
        result.push_back({std::string{expression},
                          format ? std::optional<std::string>{*format} : std::nullopt});
    }
    return result;
}

auto interpolated_expressions(std::string_view literal) -> std::vector<std::string> {
    auto result = std::vector<std::string>{};
    for (auto& part : read_interpolations(literal)) result.push_back(std::move(part.expression));
    return result;
}

namespace {

// `parsed`, an interpolation of a literal whose captures `x$` are written as
// their names, located where `place`, the interpolation as written, is: each
// capture's name stands for the capture. Unlocated when they differ otherwise.
auto located_captures(expression_text parsed, const expression_text& place) -> expression_text {
    const auto spelled = [](const expression_token& value) -> const std::string& {
        return value.spelling.empty() ? value.text : value.spelling;
    };
    auto rewritten = std::vector<rewritten_token>{};
    // The columns the names make the text shorter by, on the line it reads.
    auto shift = std::int64_t{0};
    auto shift_line = std::uint32_t{0};
    auto at = std::size_t{0};
    for (auto index = std::size_t{0}; index < parsed.tokens.size(); ++index, ++at) {
        if (!place.begin || at >= place.tokens.size()) return parsed;
        auto& value = parsed.tokens[index];
        const auto& first = place.tokens[at];
        if (first.line != shift_line) {
            shift = 0;
            shift_line = first.line;
        }
        value.line = first.line;
        value.column = static_cast<std::uint32_t>(first.column - shift);
        if (value.text == first.text) continue;
        auto last = at;
        while (last < place.tokens.size() && !place.tokens[last].text.ends_with('$')) ++last;
        if (value.kind != expression_token_kind::identifier || last == place.tokens.size() ||
            place.tokens[last].line != first.line) {
            return parsed;
        }
        const auto begin = place.position_of(at);
        auto end = place.position_of(last);
        if (!begin || !end) return parsed;
        end->column += static_cast<std::uint32_t>(spelled(place.tokens[last]).size());
        auto written = std::string{};
        for (auto part = at; part <= last; ++part) {
            written += (part == at ? "" : place.tokens[part].leading) + spelled(place.tokens[part]);
        }
        shift += static_cast<std::int64_t>(end->column - begin->column) -
            static_cast<std::int64_t>(value.text.size());
        rewritten.push_back({index, {*begin, *end}, std::move(written)});
        at = last;
    }
    if (at != place.tokens.size()) return parsed;
    parsed.begin = place.begin;
    parsed.rewritten = std::move(rewritten);
    return parsed;
}

}

auto interpolated_texts(const expression_text& text, std::size_t token)
    -> std::vector<expression_text> {
    // A literal written otherwise, whose interpolations name captures.
    if (const auto* rewritten = text.rewritten_at(token)) {
        auto written = expression_text{};
        written.tokens.push_back(text.tokens[token]);
        auto& literal = written.tokens.back();
        literal.text = rewritten->written;
        literal.spelling.clear();
        literal.leading.clear();
        literal.line = 0;
        literal.column = 0;
        written.begin = rewritten->span.begin;
        const auto places = interpolated_texts(written, 0);
        auto result = std::vector<expression_text>{};
        for (const auto& expression : interpolated_expressions(text.tokens[token].text)) {
            auto parsed = parse_expression_text(expression);
            const auto ordinal = result.size();
            result.push_back(ordinal < places.size() ? located_captures(std::move(parsed), places[ordinal])
                                                     : std::move(parsed));
        }
        return result;
    }
    const auto& value = text.tokens[token];
    const auto& literal = value.text;
    const auto begin = text.position_of(token);
    auto result = std::vector<expression_text>{};
    const auto parts = detail::scan_interpolations(literal).parts;
    const auto expressions = interpolated_expressions(literal);
    // A literal in an interpolation is written with a backslash before each
    // character that an enclosing literal escapes, once for each such literal:
    // `written_at` maps each offset of `literal` to where it is written.
    const auto& written = value.spelling.empty() ? literal : value.spelling;
    auto written_at = std::vector<std::size_t>(written.size() + 1);
    std::iota(written_at.begin(), written_at.end(), std::size_t{0});
    for (auto spelled = written; spelled.size() > literal.size();) {
        auto unescaped = std::string{};
        auto at = std::vector<std::size_t>{};
        for (auto index = std::size_t{0}; index < spelled.size(); ++index) {
            if (spelled[index] == '\\' && index + 1 < spelled.size()) ++index;
            unescaped += spelled[index];
            at.push_back(written_at[index]);
        }
        at.push_back(written.size());
        if (unescaped.size() == spelled.size()) break;
        spelled = std::move(unescaped);
        written_at = std::move(at);
    }
    // The source position of offset `offset` of `literal`, read in order.
    auto position = begin.value_or(source_position{});
    auto read = std::size_t{0};
    const auto position_at = [&](std::size_t offset) {
        const auto to = written_at[std::min(offset, written_at.size() - 1)];
        for (; read < to; ++read) {
            if (written[read] == '\n') position = {position.line + 1, 1};
            else ++position.column;
        }
        return position;
    };
    const auto raw = literal.starts_with("$R\"");
    for (auto ordinal = std::size_t{0}; ordinal < parts.size(); ++ordinal) {
        auto& parsed = result.emplace_back(parse_expression_text(expressions[ordinal]));
        if (!begin) continue;
        const auto [open, close] = parts[ordinal];
        const auto start = position_at(open + 1);
        parsed.begin = start;
        // Each token begins where its first character is written, and a
        // string literal written otherwise than its text keeps that spelling.
        auto origin = std::vector<std::size_t>{};
        detail::read_interpolation(literal, open + 1, close, raw,
            [&](char, std::size_t offset, bool) {
                origin.push_back(offset);
                return false;
            });
        origin.push_back(close);
        auto offset = std::size_t{0};
        for (auto& part : parsed.tokens) {
            offset += part.leading.size();
            const auto at = position_at(origin[std::min(offset, origin.size() - 1)]);
            part.line = at.line - start.line;
            part.column = part.line == 0 ? at.column - start.column : at.column - 1;
            const auto from = read;
            offset += (part.spelling.empty() ? part.text : part.spelling).size();
            position_at(origin[std::min(offset, origin.size() - 1)]);
            if (part.kind == expression_token_kind::string && part.spelling.empty() &&
                written.compare(from, read - from, part.text) != 0) {
                part.spelling = written.substr(from, read - from);
            }
        }
    }
    return result;
}

auto interpolated_offset(std::string_view literal, std::size_t ordinal, std::size_t offset)
    -> std::size_t {
    const auto [open, close] = detail::scan_interpolations(literal).parts.at(ordinal);
    if (literal.starts_with("$R\"")) return open + 1 + offset;
    auto read = std::size_t{0};
    const auto at = detail::read_interpolation(literal, open + 1, close, false,
        [&](char, std::size_t, bool) { return read++ == offset; });
    return at == std::string_view::npos ? close : at;
}

auto interpolated_token_offset(std::string_view literal, std::size_t ordinal,
                               const expression_text& parsed, std::size_t token,
                               std::size_t extra) -> std::size_t {
    auto at = extra;
    for (auto index = std::size_t{0}; index <= token && index < parsed.tokens.size(); ++index) {
        const auto& value = parsed.tokens[index];
        at += value.leading.size();
        if (index < token) at += (value.spelling.empty() ? value.text : value.spelling).size();
    }
    return interpolated_offset(literal, ordinal, at);
}

auto interpolated_path_offset(std::string_view literal, std::span<const std::size_t> path)
    -> std::optional<std::pair<std::size_t, std::size_t>> {
    if (path.size() < 2) return std::nullopt;
    const auto nested = interpolated_expressions(literal);
    if (path[0] >= nested.size()) return std::nullopt;
    const auto parsed = parse_expression_text(nested[path[0]]);
    if (path[1] >= parsed.tokens.size()) return std::nullopt;
    const auto& value = parsed.tokens[path[1]];
    auto inner = std::pair{std::size_t{0}, value.text.size()};
    if (path.size() > 2) {
        const auto found = interpolated_path_offset(value.text, path.subspan(2));
        if (!found) return std::nullopt;
        inner = *found;
    }
    return std::pair{interpolated_token_offset(literal, path[0], parsed, path[1], inner.first),
                     inner.second};
}

namespace {

// Whether `value` is a literal, possibly grouped or signed, `true`, `false`
// or `nullptr`, a `sizeof`, `sizeof...` or `alignof`, a name of an object
// declared with `==` or of a value template parameter, or a binary operation
// on these: a constant, whose narrowing `T{x}` checks by its value.
auto is_literal_value(const std::vector<expression_token>& tokens, const expression& value,
                      const scope_model* scopes, scope_point point) -> bool {
    const auto* node = &value;
    while ((node->kind == expression_kind::group || node->kind == expression_kind::sequence) &&
           node->children.size() == 1) {
        node = &node->children.front();
    }
    if (node->kind == expression_kind::prefix && node->children.size() == 1 &&
        node->children.front().first == node->first + 1 &&
        (tokens[node->first].text == "-" || tokens[node->first].text == "+")) {
        node = &node->children.front();
    }
    if (node->kind == expression_kind::literal) return true;
    if (node->kind == expression_kind::binary) {
        return std::ranges::all_of(node->children, [&](const expression& operand) {
            return is_literal_value(tokens, operand, scopes, point);
        });
    }
    if (tokens[node->first].text == "sizeof" || tokens[node->first].text == "alignof") {
        auto open = node->first + 1;
        if (open < node->last && tokens[open].text == "...") ++open;
        if (open >= node->last || tokens[open].text != "(") return false;
        auto depth = 0;
        for (auto at = open; at < node->last; ++at) {
            if (tokens[at].text == "(") ++depth;
            if (tokens[at].text == ")" && --depth == 0) return at + 1 == node->last;
        }
        return false;
    }
    // A call of a function declared with `==`, every overload of it, with
    // constant arguments.
    if (node->kind == expression_kind::call && scopes != nullptr && point.valid() &&
        node->children.front().kind == expression_kind::name) {
        const auto& callee = node->children.front();
        auto name = std::string{};
        for (auto at = callee.first; at < callee.last; ++at) name += tokens[at].text;
        const auto overloads = scopes->lookup_overloads(name, point);
        return !overloads.empty() &&
            std::ranges::all_of(overloads, [](const auto* entry) {
                return entry->is_constexpr_function;
            }) &&
            std::ranges::all_of(std::span{node->children}.subspan(1), [&](const expression& argument) {
                return is_literal_value(tokens, argument, scopes, point);
            });
    }
    if (node->kind != expression_kind::name) return false;
    if (scopes != nullptr && point.valid()) {
        auto name = std::string{};
        for (auto at = node->first; at < node->last; ++at) name += tokens[at].text;
        if (const auto* found = scopes->lookup(name, point); found != nullptr) {
            const auto* resolved = scopes->resolve(*found);
            return resolved != nullptr && resolved->is_constant;
        }
    }
    if (node->last != node->first + 1) return false;
    const auto& text = tokens[node->first].text;
    return text == "true" || text == "false" || text == "nullptr";
}

// The type part of `initializes_through_braced`: a class type that may have
// an initializer_list constructor, which is a specialization such as
// `std::vector<T>`, a type declared in the translation unit that declares one
// (`operator=: (out this, l: std::initializer_list<T>)`), an alias of one, a
// `decltype` type, which may also be a reference that `braced` binds, or
// a type template parameter other than one that a function's `forward`
// parameter may deduce as a reference, which `braced` would not extend the
// lifetime of a temporary through. Any other name, such as a Cpp1 one or a
// member type `std::vector<T>::size_type`, may be a class template whose
// arguments the initializer deduces, or an arithmetic type that a constant
// initializer narrows to. Another type of this translation unit keeps `T{x}`,
// which may call its private constructor where `braced` could not.
// `followed`: the aliases followed, of which one that leads back to itself names none.
auto names_braced_type(const type_id& type, const scope_model* scopes, scope_point point,
                       chain<const scope_model::entry*>& followed) -> bool {
    const auto* core = &type;
    while (core->kind == type_kind::constant && !core->children.empty()) {
        core = &core->children.front();
    }
    if (core->kind == type_kind::decltype_of) return true;
    // A name with template arguments is not arithmetic, and one without holds
    // no expression that a context would render.
    const auto has_arguments = std::ranges::any_of(
        core->components, [](const auto& component) { return component.has_arguments; });
    if (core->kind != type_kind::name || core->components.empty() ||
        (!has_arguments && is_arithmetic_type(render_cpp1_type(*core, nullptr)))) {
        return false;
    }
    const auto& last = core->components.back();
    if (last.identifier == "cpp1_ref" || last.identifier == "cpp1_rvalue_ref") return false;
    if (scopes == nullptr || !point.valid()) return last.has_arguments;
    if (is_reference_type(*core, *scopes, point)) return false;
    auto name = std::string{core->is_global ? "::" : ""};
    for (auto index = std::size_t{0}; index < core->components.size(); ++index) {
        if (index != 0) name += "::";
        name += core->components[index].identifier;
    }
    const auto* entry = scopes->lookup(name, point);
    if (entry != nullptr) entry = scopes->resolve(*entry);
    if (entry == nullptr) return last.has_arguments;
    if (entry->kind == scope_model::entry_kind::template_parameter) {
        return !last.has_arguments && !scopes->forward_deduces(*entry);
    }
    if (entry->kind != scope_model::entry_kind::type) return last.has_arguments;
    if (entry->alias.empty()) return scopes->declares_list_constructor(*entry);
    return followed.add(entry) && names_braced_type(parse_type(entry->alias), scopes, entry->point(), followed);
}

}

auto initializes_through_braced(const type_id& type, const std::vector<expression_token>& tokens,
                                const expression& value, const scope_model* scopes,
                                scope_point point) -> bool {
    // A grouped list `((1, 2))` is one braced value, `T{{1, 2}}`.
    const auto* node = &value;
    while ((node->kind == expression_kind::group || node->kind == expression_kind::sequence) &&
           node->children.size() == 1) {
        node = &node->children.front();
    }
    if (node->kind == expression_kind::group) return false;
    // So is a pack expansion `(xs...)`.
    if (node->last > node->first && tokens[node->last - 1].text == "...") return false;
    auto followed = chain<const scope_model::entry*>{};
    return !is_literal_value(tokens, value, scopes, point) && names_braced_type(type, scopes, point, followed);
}

auto is_constant_value(const std::vector<expression_token>& tokens, const expression& value,
                       const scope_model* scopes, scope_point point) -> bool {
    return is_literal_value(tokens, value, scopes, point);
}

auto value_initializes_through_braced(const type_id& type,
                                      const std::vector<expression_token>& tokens,
                                      const expression& value, const scope_model* scopes,
                                      scope_point point) -> bool {
    if (initializes_through_braced(type, tokens, value, scopes, point)) return true;
    return !is_list_group(tokens, value) && !is_literal_value(tokens, value, scopes, point) &&
        may_be_reference_type(type, scopes, point);
}

auto may_be_reference_type(const type_id& type, const scope_model* scopes, scope_point point,
                           bool any_parameter) -> bool {
    const auto* core = &type;
    while (core->kind == type_kind::constant && !core->children.empty()) {
        core = &core->children.front();
    }
    if (core->kind != type_kind::name || core->components.empty()) return false;
    const auto& last = core->components.back();
    if (last.identifier == "cpp1_ref" || last.identifier == "cpp1_rvalue_ref") return true;
    if (scopes == nullptr || !point.valid()) return false;
    if (is_reference_type(*core, *scopes, point)) return true;
    // A type template parameter that a `forward` parameter deduces may be a reference.
    if (core->components.size() != 1 || last.has_arguments) return false;
    const auto* entry = scopes->lookup(last.identifier, point);
    if (entry != nullptr) entry = scopes->resolve(*entry);
    return entry != nullptr && entry->kind == scope_model::entry_kind::template_parameter &&
        (any_parameter || scopes->forward_deduces(*entry));
}

auto is_type_subject(const std::vector<expression_token>& tokens, const expression& node,
                     const scope_model& scopes, scope_point point) -> bool {
    const auto options = cpp1_expression_options{.scopes = &scopes, .point = point};
    return tree_renderer{options}.is_type_subject(tokens, node);
}

auto is_cpp2_support_name(std::string_view name) -> bool {
    return std::find(support_names.begin(), support_names.end(), name) != support_names.end();
}

auto is_cpp2_support_name(std::string_view name, bool checked_arithmetic) -> bool {
    return is_cpp2_support_name(name) ||
        (checked_arithmetic &&
         std::find(wrapping_names.begin(), wrapping_names.end(), name) != wrapping_names.end());
}

auto binary_operator(const std::vector<expression_token>& tokens, const expression& node,
                     std::size_t index) -> std::string {
    auto result = std::string{};
    for (auto at = node.children[index - 1].last; at < node.children[index].first; ++at) {
        result += tokens[at].text;
    }
    return result;
}

auto comparison_kind(std::string_view op) noexcept -> char {
    return op == "<" || op == "<=" ? 'l' : op == ">" || op == ">=" ? 'g'
        : op == "==" ? 'e' : op == "!=" ? 'n' : '\0';
}

}
