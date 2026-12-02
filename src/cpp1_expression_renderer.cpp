#include "cpp1_expression_renderer.hpp"
#include "brackets.hpp"
#include "cpp1_text.hpp"
#include "ir_walk.hpp"

#include <cppfrontier/ast.hpp>
#include <cppfrontier/expression.hpp>
#include <cppfrontier/ir.hpp>
#include <cppfrontier/token.hpp>
#include <cppfrontier/type.hpp>

#include <algorithm>
#include <array>
#include <cctype>
#include <map>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_set>
#include <utility>
#include <vector>

namespace cppfrontier {
namespace {

// The `static_assert` message of an inspect alternative's value.
constexpr auto inspect_value_message =
    std::string_view{"inspect alternative value does not initialize the result type"};

// The objects of the innermost `lazy_objects_scope` on this thread.
thread_local const std::vector<lazy_object>* current_lazy_objects = nullptr;

// The checks of the innermost `runtime_checks_scope` on this thread.
thread_local const runtime_checks* current_runtime_checks = nullptr;

// The experiments of the innermost `experiments_scope` on this thread.
thread_local const experiment_set* current_experiments = nullptr;

// `text` as one macro argument: parenthesized when it may hold a comma outside
// parentheses, as in template arguments, a braced list or a lambda's captures.
auto macro_argument(std::string text) -> std::string {
    // A function expression is a placeholder for a lambda, whose captures may hold commas.
    auto comma = text.find("__cpp2_function_expression_") != std::string::npos;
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
    std::string_view{"finally"}, std::string_view{"cpp1_ref"},
    std::string_view{"cpp1_rvalue_ref"},
};

// Support names of experiment `checked-arithmetic`.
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

// Whether the number token `text` is an integer literal, including a hexadecimal
// or binary one.
auto is_integer_literal_token(std::string_view text) -> bool {
    return detail::integer_literal_suffix(text).has_value();
}

// Decides which expressions of a statement are known to have an integer
// type, for the `checked-arithmetic` experiment. Known are an integer
// literal; a local, parameter, value template parameter or data member
// declared with an integer type or an alias of one, a data member named `x`, `this.x` or `that.x`, a local
// or statement parameter whose deduced type comes from a known integer
// initializer, or a capture of a known integer; `x as T` and `: T = x` with
// an integer `T`; and the arithmetic, shift, bitwise, sign, `~`, `++` and
// `--` operators applied to known operands. Anything else, such as a call, a
// member of another object or a deduced type, is not known and keeps the
// plain operators.
class integer_knowledge final {
public:
    // `bound` names the locals bound within the text, which `scopes` does not know.
    integer_knowledge(const std::vector<expression_token>& tokens, const scope_model* scopes,
                      scope_point point, const std::vector<std::string>& bound = {},
                      int depth = 0, const std::vector<std::string>* captures = nullptr)
        : tokens_{tokens}, scopes_{scopes}, point_{point}, bound_{bound}, depth_{depth},
          captures_{captures} {}

    [[nodiscard]] auto known(const expression& node) const -> bool {
        switch (node.kind) {
        case expression_kind::sequence:
            // The root of a parsed text holds the one expression it is.
            return node.children.size() == 1 && node.children.front().first == node.first &&
                node.children.front().last == node.last && known(node.children.front());
        case expression_kind::literal:
            return node.last == node.first + 1 &&
                tokens_[node.first].kind == expression_token_kind::number &&
                is_integer_literal_token(tokens_[node.first].text);
        case expression_kind::name: {
            // A name, possibly qualified, as `M::n`.
            auto spelling = std::string{};
            for (auto index = node.first; index < node.last; ++index) {
                if (tokens_[index].kind != expression_token_kind::identifier &&
                    tokens_[index].text != "::") {
                    return false;
                }
                spelling += tokens_[index].text;
            }
            return declared_integer(spelling);
        }
        case expression_kind::group:
            return node.children.size() == 1 && node.last == node.children.front().last + 1 &&
                known(node.children.front());
        case expression_kind::member:
            return member_integer(node);
        case expression_kind::prefix:
            for (auto index = node.first; index < node.children.front().first; ++index) {
                const auto op = std::string_view{tokens_[index].text};
                if (op != "-" && op != "+" && op != "~") return false;
            }
            return known(node.children.front());
        case expression_kind::postfix:
            return (tokens_[node.op].text == "++" || tokens_[node.op].text == "--") &&
                known(node.children.front());
        case expression_kind::binary:
            for (auto index = std::size_t{1}; index < node.children.size(); ++index) {
                static constexpr auto integer_operators = std::array<std::string_view, 10>{
                    "+", "-", "*", "/", "%", "<<", ">>", "&", "|", "^"};
                const auto op = binary_operator(tokens_, node, index);
                if (std::find(integer_operators.begin(), integer_operators.end(), op) ==
                    integer_operators.end()) {
                    return false;
                }
            }
            return std::all_of(node.children.begin(), node.children.end(),
                               [&](const expression& child) { return known(child); });
        case expression_kind::is_as:
            return tokens_[node.op].text == "as" &&
                integer_type(type_of(node.children[1]), point_);
        case expression_kind::typed_value:
            return integer_type(type_of(node.children[0]), point_);
        default:
            return false;
        }
    }

private:
    const std::vector<expression_token>& tokens_;
    const scope_model* scopes_;
    scope_point point_;
    const std::vector<std::string>& bound_;
    // Initializers of deduced locals followed so far, which bounds the recursion.
    int depth_;
    // The captures known to be integers, which name lookup does not find.
    const std::vector<std::string>* captures_;

    [[nodiscard]] auto type_of(const expression& node) const -> type_id {
        return parse_dependent_type(tokens_, node.first, node.last, scopes_, point_);
    }

    [[nodiscard]] auto declared_integer(std::string_view name) const -> bool {
        if (scopes_ == nullptr || !point_.valid() ||
            std::find(bound_.begin(), bound_.end(), name) != bound_.end()) {
            return false;
        }
        if (captures_ != nullptr && std::ranges::find(*captures_, name) != captures_->end()) {
            return true;
        }
        return integer_object(scopes_->lookup(name, point_));
    }

    // `this.x` or `that.x`: a data member of the type whose members are visible.
    [[nodiscard]] auto member_integer(const expression& node) const -> bool {
        if (scopes_ == nullptr || !point_.valid() || tokens_[node.op].text != "." ||
            node.children.size() != 2) {
            return false;
        }
        const auto& object = node.children[0];
        const auto& member = node.children[1];
        if (object.kind != expression_kind::name || object.last != object.first + 1 ||
            (tokens_[object.first].text != "this" && tokens_[object.first].text != "that") ||
            member.kind != expression_kind::name || member.last != member.first + 1) {
            return false;
        }
        const auto* type = scopes_->enclosing_type(point_);
        return type != nullptr &&
            integer_object(scopes_->member(*type, tokens_[member.first].text));
    }

    // Whether `type`, named at `point`, is an integer type, also through the
    // type aliases declared here, `I: type == int`.
    [[nodiscard]] auto integer_type(type_id type, scope_point point) const -> bool {
        for (auto step = 0; step < 8; ++step) {
            if (is_integer_type(type)) return true;
            const auto& core = type.core();
            if (scopes_ == nullptr || !point.valid() || pointer_depth(type) != 0 ||
                core.kind != type_kind::name ||
                std::ranges::any_of(core.components, &type_name_component::has_arguments)) {
                return false;
            }
            auto name = std::string{core.is_global ? "::" : ""};
            for (const auto& component : core.components) {
                name += (&component == &core.components.front() ? "" : "::") +
                    component.identifier;
            }
            const auto* found = scopes_->lookup(name, point);
            if (found != nullptr) found = scopes_->resolve(*found);
            if (found == nullptr || found->kind != scope_model::entry_kind::type ||
                found->alias.empty()) {
                return false;
            }
            type = parse_type(found->alias);
            point = {found->scope, found->ordinal};
        }
        return false;
    }

    // Whether `found` is an object declared with an integer type, or a local
    // deduced from a known integer initializer.
    [[nodiscard]] auto integer_object(const scope_model::entry* found) const -> bool {
        if (found == nullptr) return false;
        // A using-declaration names the object it declares.
        found = scopes_->resolve(*found);
        using kind = scope_model::entry_kind;
        // A value template parameter `N: int`.
        if (found->kind == kind::template_parameter) {
            return !found->type.empty() && !found->type.is_wildcard() &&
                integer_type(found->type, {found->scope, found->ordinal});
        }
        if (found->kind != kind::object && found->kind != kind::parameter &&
            found->kind != kind::statement_parameter) {
            return false;
        }
        // A typed pack or `forward` parameter has a deduced Cpp1 type that
        // only converts to its declared one.
        if (const auto* parameter = found->declared_parameter;
            found->kind == kind::parameter && parameter != nullptr &&
            (parameter->is_variadic || parameter->passing == passing_style::forward)) {
            return false;
        }
        if (!found->type.is_wildcard()) {
            return integer_type(found->type, {found->scope, found->ordinal});
        }
        // `x := 1` and a statement parameter `(i := 1)` deduce their types
        // from their initializers.
        const auto* statement = found->declaring_statement;
        if (found->type.constraint() != nullptr || statement == nullptr || depth_ >= 8) {
            return false;
        }
        const auto deduced = [&](const parsed_expression& text, scope_point point) {
            const auto& initializer = text.tree();
            return !text.empty() &&
                integer_knowledge{initializer.tokens, scopes_, point, {}, depth_ + 1, captures_}
                    .known(initializer.root);
        };
        if (const auto* block = std::get_if<statement::block_form>(&statement->form)) {
            for (const auto& parameter : block->parameters) {
                if (&parameter.value == found->declared_parameter) {
                    return deduced(parameter.initializer, scopes_->at(parameter));
                }
            }
            return false;
        }
        if (!statement->is<statement::declaration_form>()) return false;
        const auto& declaration = statement->as<statement::declaration_form>().declaration;
        return declaration && deduced(declaration->initializer, scopes_->at(*statement));
    }
};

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

// The argument `,"{:spec}"` of `cpp2::to_string` for the format specification `spec`.
auto format_argument(std::string_view spec) -> std::string {
    auto result = std::string{",\"{:"};
    for (const auto value : spec) {
        if (value == '"' || value == '\\') result += '\\';
        result += value;
    }
    return result + "}\"";
}

// Whether `entry` is a template parameter or an alias of a type that names one
// or a `decltype`.
auto is_dependent_scope(const scope_model::entry* entry, const scope_model& scopes, int depth)
    -> bool {
    if (entry == nullptr || depth > 8) return false;
    if (entry->kind == scope_model::entry_kind::template_parameter) return true;
    if (entry->kind != scope_model::entry_kind::type || entry->alias.empty()) return false;
    if (mentions_decltype(parse_type(entry->alias))) return true;
    const auto parsed = parse_expression_text(entry->alias);
    const auto point = scope_point{entry->scope, entry->ordinal};
    return std::any_of(parsed.tokens.begin(), parsed.tokens.end(), [&](const auto& value) {
        return value.kind == expression_token_kind::identifier &&
            is_dependent_scope(scopes.lookup(value.text, point), scopes, depth + 1);
    });
}

// Whether `entry` is a type nested in a template, a dependent scope in a
// qualified name, as for a data member's type.
auto is_nested_in_template(const scope_model::entry* entry, const scope_model& scopes) -> bool {
    if (entry == nullptr || entry->kind != scope_model::entry_kind::type ||
        !entry->alias.empty()) {
        return false;
    }
    for (const auto* owner = scopes.enclosing_type({entry->scope, entry->ordinal});
         owner != nullptr; owner = scopes.enclosing_type({owner->scope, owner->ordinal})) {
        if (owner->is_template) return true;
    }
    return false;
}

auto is_literal_value(const std::vector<expression_token>& tokens, const expression& value,
                      const scope_model* scopes, scope_point point) -> bool;

class tree_renderer final {
public:
    explicit tree_renderer(const cpp1_expression_options& options) : options_{options} {}

    auto render_text(std::string_view text) -> std::string {
        return render_parsed(parse_expression_text(text, options_.experiments.enabled("try-operator"),
                                                   options_.experiments.enabled("comprehension")));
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
            "cpp2::impl::as<" + render_cpp1_expression_type(type_of(cast.children[1])) + ">(" +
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

    auto is_type_subject(const std::vector<expression_token>& tokens, const expression& node)
        -> bool {
        use_tokens(&tokens);
        return subject_type(node).has_value();
    }

private:
    const cpp1_expression_options& options_;
    const std::vector<cppfrontier::expression_token>* tokens_ = nullptr;
    // The run of adjacent string literals in `tokens_` that `string_text`
    // last rendered, and whether one of them interpolates.
    struct string_run {
        std::size_t first;
        std::size_t last;
        bool interpolates;
    };
    std::optional<string_run> string_run_;

    // Renders `tokens` from now on, and returns the tokens rendered before.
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
    // Whether the check that `enabled` turns on applies: a requires-expression
    // is not evaluated, and a check there would make an invalid operation an
    // error rather than an unsatisfied requirement.
    [[nodiscard]] auto checks(bool enabled) const -> bool { return enabled && requirements_ == 0; }
    // Positive while rendering an unevaluated copy of an inspect alternative's
    // value, which stays on one line so that the evaluated copy after it keeps
    // the value's source lines.
    int one_line_ = 0;
    // Positive while rendering the body of an inspect expression's lambda, a
    // block scope where a lambda may capture.
    int inspect_bodies_ = 0;
    // The hoisted name of each `?` rendered, by path and operator token, so
    // that rendering an operand again hoists nothing more.
    std::map<std::pair<std::vector<std::size_t>, std::size_t>, std::string> try_names_;
    // The hoisted name of each temporary that a `?` operand refers into.
    std::map<const expression*, std::string> try_roots_;
    // The names bound by the for-comprehension generators and inspect
    // alternatives (experiment `patterns`) enclosing the text being rendered.
    std::vector<std::string> bound_names_;
    // The token of the name being rendered when template arguments follow it,
    // which a base's qualifier names with `template`: `this->template f<1>`.
    std::size_t template_name_ = std::string::npos;

    // The capture-default of a lambda in the rendered text, none outside a function.
    [[nodiscard]] auto capture_default() const -> std::string {
        return options_.nonlocal && inspect_bodies_ == 0 ? "" : "&";
    }

    [[nodiscard]] auto token(std::size_t index) const -> std::string_view {
        return index < tokens_->size() ? std::string_view{(*tokens_)[index].text}
                                       : std::string_view{};
    }

    // The token at `index` as keyword rules read it, `__identifier__type` for
    // an escaped name.
    [[nodiscard]] auto keyword(std::size_t index) const -> std::string_view {
        return index < tokens_->size() ? keyword_text((*tokens_)[index]) : std::string_view{};
    }

    [[nodiscard]] auto leading(std::size_t index) const -> std::string {
        const auto& value = (*tokens_)[index].leading;
        if (one_line_ > 0 && value.find('\n') != std::string::npos) return " ";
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
        const auto value = leading(node.children[index - 1].last) +
            leading(node.children[index].first);
        const auto last = value.rfind('\n');
        if (last == std::string::npos) return {};
        return std::string(static_cast<std::size_t>(std::count(value.begin(), value.end(), '\n')),
                           '\n') + value.substr(last + 1);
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

    [[nodiscard]] auto last_use_at(std::size_t index) const -> const last_use* {
        if (options_.last_uses == nullptr || lvalue_operands_ > 0) return nullptr;
        for (const auto& use : *options_.last_uses) {
            if (use.path.size() == path_.size() + 1 && use.path.back() == index &&
                std::equal(path_.begin(), path_.end(), use.path.begin()) &&
                use.name == token(index)) {
                return &use;
            }
        }
        return nullptr;
    }

    // Whether the interpolated string literals [index, last], rendered as a `+`
    // concatenation, are the operand of an operator that binds tighter than
    // `+`, of a `+` or `-` on their left, or of a fold expression.
    [[nodiscard]] auto concatenation_needs_parentheses(std::size_t index, std::size_t last) const
        -> bool {
        static constexpr auto tighter = std::array<std::string_view, 9>{
            "*", "/", "%", ".", "[", "->", ".*", "->*", "("};
        const auto binary = [&](std::size_t at) {
            return at < tokens_->size() && (*tokens_)[at].kind == expression_token_kind::punctuation &&
                token(at) != "(" && token(at) != ")" && token(at) != "," && token(at) != "...";
        };
        const auto before = index > 0 ? token(index - 1) : std::string_view{};
        const auto after = token(last + 1);
        return std::find(tighter.begin(), tighter.end(), after) != tighter.end() ||
            before == "*" || before == "/" || before == "%" || before == "+" || before == "-" ||
            before == "!" || before == "~" || before == "&" || before == "..." ||
            (index > 1 && binary(index - 1) && token(index - 2) == "...") ||
            (binary(last + 1) && token(last + 2) == "...");
    }

    [[nodiscard]] auto is_string(std::size_t index) const -> bool {
        return index < tokens_->size() && (*tokens_)[index].kind == expression_token_kind::string;
    }

    [[nodiscard]] auto interpolates(std::size_t index) const -> bool {
        const auto& text = (*tokens_)[index].text;
        return text.starts_with("$R\"") || !detail::scan_interpolations(text).parts.empty();
    }

    // Adjacent string literals are one operand: when one interpolates, the
    // first renders them all, joined by `+` where a piece is no literal.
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
        if (!any) return (*tokens_)[index].text;
        if (index != first) return {};
        auto text = std::string{};
        for (auto at = first; at <= last; ++at) {
            path_.push_back(at);
            auto piece = render_string((*tokens_)[at].text);
            path_.pop_back();
            if (at != first) {
                text += text.ends_with('"') && (piece.starts_with('"') || piece.starts_with("R\""))
                    ? " " : " + ";
            }
            text += piece;
        }
        // Rendering an interpolation renders other tokens.
        string_run_ = run;
        return concatenation_needs_parentheses(first, last) ? "(" + text + ")" : text;
    }

    auto token_text(std::size_t index) -> std::string {
        const auto& value = (*tokens_)[index];
        if (value.kind == expression_token_kind::string) return string_text(index);
        if (value.kind != expression_token_kind::identifier) return value.text;
        auto text = identifier_text(index);
        // A member name's last use applies only to a UFCS call; see `render_ufcs`.
        if (const auto* use = index > 0 && token(index - 1) == "." ? nullptr : last_use_at(index)) {
            switch (use->kind) {
            case last_use_kind::move: return "cpp2::move(" + text + ")";
            case last_use_kind::forward: return "CPP2_FORWARD(" + text + ")";
            // A dependent base's member is named through the moved object.
            case last_use_kind::this_member:
                return "cpp2::move(*this)." +
                    (text.starts_with("this->") ? text.substr(6) : text);
            }
        }
        return text;
    }

    // Whether identifier `index`, with the `A::` qualifiers before it, names a
    // lazy object (experiment `lazy`).
    auto names_lazy_object(std::size_t index) -> bool {
        const auto& value = (*tokens_)[index];
        const auto named = [&](const auto& object) { return object.name == value.text; };
        if (current_lazy_objects == nullptr) return false;
        const auto& objects = *current_lazy_objects;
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
             type = scopes.enclosing_type({type->scope, type->ordinal})) {
            if (found != nullptr && found != scopes.lookup(name, {type->scope, type->ordinal}) &&
                (found != scopes.member(*type, name) || scopes.declared_in(*found, *type))) {
                return {};
            }
            if (type->bases.empty()) continue;
            auto in_template = false;
            for (const auto* outer = type; outer != nullptr && !in_template;
                 outer = scopes.enclosing_type({outer->scope, outer->ordinal})) {
                in_template = outer->is_template;
            }
            if (!in_template) return {};
            for (const auto& base : type->bases) {
                const auto* member = scopes.base_member(base, name, {type->scope, type->ordinal});
                if (member == nullptr) continue;
                const auto non_static = member->kind == scope_model::entry_kind::object
                    ? !member->is_static_or_alias : scopes.overload_has_this(*member);
                if (non_static && type != innermost) return {};
                return non_static && scopes.lookup("this", options_.point) != nullptr &&
                        !options_.nonlocal && !options_.constant
                    ? std::string{"this->"} : render_cpp1_expression_type(base) + "::";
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
        // `type T::member` marks a dependent type.
        if (keyword && value.text == "type" && !member && previous != "::" &&
            index + 1 < tokens_->size() &&
            (*tokens_)[index + 1].kind == expression_token_kind::identifier) {
            return "typename";
        }
        if (keyword && value.text == "this" && !member) return "(*this)";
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
            return qualifier + cpp1_identifier(value.text);
        }
        return cpp1_identifier(value.text);
    }

    // `$R"d(text (expr)$ text)d"` joins raw pieces and `cpp2::to_string(expr)`
    // (or `cpp2::to_string(expr,"{:spec}")` for `(expr:spec)$`),
    // omitting empty pieces.
    auto render_raw_interpolation(std::string_view text) -> std::string {
        const auto open = text.find('(');
        const auto close = text.rfind(')');
        if (open == std::string_view::npos || close == std::string_view::npos || close < open) {
            return std::string{text.substr(1)};
        }
        const auto delimiter = text.substr(3, open - 3);
        auto pieces = std::vector<std::string>{};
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
            auto piece = "cpp2::to_string(" + render_text(without_comments(expression));
            path_.pop_back();
            if (format) piece += format_argument(*format);
            pieces.push_back(piece + ")");
            chunk_begin = end + 2;
        }
        add_raw(text.substr(chunk_begin, close - chunk_begin));
        if (ordinal == 0) {
            return pieces.empty() ? "R\"" + std::string{delimiter} + "()" + std::string{delimiter} + "\""
                                  : pieces.front();
        }
        return join_interpolation(pieces);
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

    auto render_string(std::string_view text) -> std::string {
        if (text.starts_with("$R\"")) return render_raw_interpolation(text);
        const auto quote = text.find('"');
        if (quote == std::string_view::npos || (quote > 0 && text[quote - 1] == 'R')) {
            return std::string{text};
        }
        const auto parts = detail::scan_interpolations(text).parts;
        if (parts.empty()) return std::string{text};
        auto pieces = std::vector<std::string>{};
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
            auto piece = "cpp2::to_string(" + render_text(without_comments(expression));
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
        return join_interpolation(pieces);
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

    // `e?` hoists `auto&& name = cpp2::try_hold(e); if (!name) return
    // cpp2::try_failure(name);` before the statement, after the hoists of any
    // `?` within `e`, and reads as `*name` forwarded. `try_hold` keeps an
    // lvalue a reference and moves an rvalue into a temporary that the
    // reference extends. Each value that `e` refers into (`try_roots`), as
    // `mk()` in `mk()[0]?`, is hoisted first, as `auto&& root = mk();`, so
    // that it lives as long as the reference.
    auto render_try(const expression& node) -> std::string {
        auto& name = try_names_[{path_, node.op}];
        if (name.empty()) {
            auto& hoists = *options_.try_hoists;
            for (const auto* root : try_roots(node.children.front())) {
                const auto value = render(*root);
                const auto held = std::string{generated_name_prefix} + "try_" +
                    std::to_string(hoists.count++);
                hoists.statements.push_back("auto&& " + held + " = " + value + ";");
                try_roots_[root] = "CPP2_FORWARD(" + held + ")";
            }
            const auto operand = render(node.children.front());
            name = std::string{generated_name_prefix} + "try_" + std::to_string(hoists.count++);
            hoists.statements.push_back("auto&& " + name + " = cpp2::try_hold(" + operand +
                "); if (!" + name +
                ") return cpp2::try_failure(CPP2_FORWARD(" + name + "));");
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

    // A name marked `type` is a type: `type T::y<int>` is `typename T::template y<int>`.
    [[nodiscard]] auto is_marked_type(std::size_t index) const -> bool {
        return keyword(index) == "type" && index + 1 < tokens_->size() &&
            (*tokens_)[index + 1].kind == expression_token_kind::identifier;
    }

    // The member templates of a dependent scope in a qualified name, which take
    // `template`: `base<T>::f<int>` is `base<T>::template f<int>`.
    [[nodiscard]] auto dependent_member_templates(const expression& node) const
        -> std::vector<std::size_t> {
        auto result = std::vector<std::size_t>{};
        if (options_.scopes == nullptr && options_.dependent_names.empty()) return result;
        auto dependent = false;
        for (auto index = node.first; index + 2 < node.last; ++index) {
            const auto& value = (*tokens_)[index];
            const auto identifier = value.kind == expression_token_kind::identifier;
            const auto* found = identifier && options_.scopes != nullptr
                ? options_.scopes->lookup(value.text, options_.point) : nullptr;
            dependent = dependent || value.text == "decltype" ||
                (identifier && std::ranges::find(options_.dependent_names, value.text) !=
                     options_.dependent_names.end()) ||
                (found != nullptr && (is_dependent_scope(found, *options_.scopes, 0) ||
                                      is_nested_in_template(found, *options_.scopes)));
            if (dependent && value.text == "::" &&
                (*tokens_)[index + 1].kind == expression_token_kind::identifier &&
                token(index + 2) == "<") {
                result.push_back(index + 1);
            }
        }
        return result;
    }

    auto render_name(const expression& node) -> std::string {
        if (is_marked_type(node.first)) return render_cpp1_expression_type(type_of(node));
        const auto saved = template_name_;
        template_name_ = node.first + 1 < node.last && token(node.first + 1) == "<"
            ? node.first : std::string::npos;
        auto result = splice(node.first, node.last, node.children, name_texts(node),
                             dependent_member_templates(node));
        template_name_ = saved;
        return result;
    }

    // The rendered template argument lists of a name. Template arguments
    // spelled with a leading `*`, `const` or `type`, and function types, are types.
    auto name_texts(const expression& node) -> std::vector<std::string> {
        auto texts = render_children(node);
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
            // by `->` or `throws`, which no expression is.
            const auto is_function_type = [&](const auto& argument) {
                if (token(argument.first) != "(") return false;
                auto nesting = 0;
                for (auto position = argument.first; position < argument.second; ++position) {
                    const auto value = token(position);
                    if (value == "(" || value == "[" || value == "{") ++nesting;
                    else if ((value == ")" || value == "]" || value == "}") && --nesting == 0) {
                        return position + 1 < argument.second &&
                            (token(position + 1) == "->" || token(position + 1) == "throws");
                    }
                }
                return false;
            };
            // With type operators, `type (A) | B` is marked too.
            const auto is_type = [&](const auto& argument) {
                return argument.first < argument.second &&
                    (token(argument.first) == "*" || token(argument.first) == "const" ||
                     is_marked_type(argument.first) || is_function_type(argument) ||
                     (type_options().type_operators && keyword(argument.first) == "type" &&
                      argument.first + 1 < argument.second && token(argument.first + 1) == "("));
            };
            if (std::none_of(arguments.begin(), arguments.end(), is_type)) continue;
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
                          options_.point, options_.dependent_names, type_options()))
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

    auto render(const expression& node) -> std::string {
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
            const auto& value = node.children[1];
            const auto list = value.kind == expression_kind::group && value.children.size() != 1;
            return list ? value_initialized(type_of(node.children[0]), inner(value))
                        : one_value_initialized(type_of(node.children[0]), value, inner(value));
        }
        case expression_kind::call:
            return render_call(node);
        // A fold that shares a call's parentheses, `f(xs + ...)`, gets its own.
        case expression_kind::fold:
            return token(node.first) == "(" ? verbatim(node) : "(" + verbatim(node) + ")";
        case expression_kind::subscript:
            return render_subscript(node);
        case expression_kind::conditional:
            return verbatim(node);
        case expression_kind::member:
            return render_member(node);
        case expression_kind::postfix:
            if (token(node.op) == "?" && options_.try_hoists != nullptr) return render_try(node);
            if (token(node.op) == "*") {
                return checks(options_.check_null_dereference)
                    ? "*cpp2::impl::assert_not_null(" + render(node.children.front()) + ")"
                    : "*" + render(node.children.front());
            }
            if (token(node.op) == "&") {
                // `&T::member` is a pointer to member only without parentheses.
                const auto& operand = node.children.front();
                auto text = render(operand);
                return operand.kind == expression_kind::name && text.find("::") != std::string::npos
                    ? "&" + text : "&(" + text + ")";
            }
            if (token(node.op) == "++" || token(node.op) == "--") {
                const auto& operand = node.children.front();
                if (checks(options_.check_arithmetic) && known_integer(operand)) {
                    return std::string{token(node.op) == "++" ? "cpp2::checked_add_assign("
                                                               : "cpp2::checked_sub_assign("} +
                        render(operand) + ", 1)";
                }
                return std::string{token(node.op)} + render(operand);
            }
            if (token(node.op) == "~") return "~" + render(node.children.front());
            return postfix_chain(node);
        case expression_kind::argument: {
            // `move xs...` expands `std::move(xs)`.
            const auto* operand = &node.children.front();
            const auto expansion = operand->kind == expression_kind::postfix &&
                token(operand->op) == "...";
            if (expansion) operand = &operand->children.front();
            const auto suffix = std::string{expansion ? "..." : ""};
            if (token(node.op) == "move") return "std::move(" + render(*operand) + ")" + suffix;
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
                return "cpp2::impl::out(&" + render_lvalue(*operand) + ")" + suffix;
            }
            return verbatim(node);
        }
        case expression_kind::prefix:
            // `-x` on a known integer, other than a literal, is `cpp2::checked_neg(x)`.
            if (checks(options_.check_arithmetic) && node.children.front().first == node.first + 1 &&
                token(node.first) == "-" &&
                node.children.front().kind != expression_kind::literal &&
                known_integer(node.children.front())) {
                return "cpp2::checked_neg(" + inner(node.children.front()) + ")";
            }
            return verbatim(node);
        case expression_kind::binary:
            return render_binary(node);
        case expression_kind::assignment:
            return render_assignment(node);
        case expression_kind::is_as:
            if (token(node.op) == "as") {
                const auto type = render_cpp1_expression_type(type_of(node.children[1]));
                const auto as = std::string{"cpp2::impl::as_<"};
                // An integer or character literal is checked at compile time.
                if (is_as_literal(node.children[0])) {
                    return as + type + ", " + raw(node.children[0]) + ">()";
                }
                return as + type + ">(" + render(node.children[0]) +
                    (options_.constant ? " CPP2_SOURCE_LOCATION_NONE_AS)" : ")");
            }
            if (raw(node.children[1]) == "_") return "true";
            if (const auto subject = subject_type(node.children[0])) {
                return render_is(*subject, node.children[1], true);
            }
            // In a type, a name may be a type or a constant, and
            // `cpp2::impl::type_is` takes either.
            if (options_.type_argument && options_.scopes == nullptr &&
                node.children[0].kind == expression_kind::name &&
                node.children[1].kind == expression_kind::sequence) {
                return render_is(render(node.children[0]), node.children[1], true);
            }
            return render_is(render(node.children[0]), node.children[1]);
        case expression_kind::inspect:
            return render_inspect(node);
        case expression_kind::comprehension:
            return render_comprehension(node);
        case expression_kind::range:
            return "cpp2::range(" + render(node.children[0]) + "," + render(node.children[1]) +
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
                auto rendered = render_cpp1_expression_type(type);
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
                                               options_.dependent_names, type_options());
        return render_cpp1_type_declaration(type,
            std::string{type.core().is_function() ? "" : qualifier} +
                (token(node.op + 1) == "..." ? "..." : "") + std::string{token(node.op)});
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
    auto render_is(const std::string& subject, const expression& pattern,
                   bool type_subject = false) -> std::string {
        if (pattern.kind != expression_kind::sequence) {
            const auto generic = options_.scopes == nullptr || !options_.point.valid() ||
                requirements_ > 0 || options_.scopes->in_template(options_.point);
            return std::string{generic ? "cpp2::impl::is(" : "cpp2::impl::is_value("} + subject +
                ", " + render(pattern) + ")";
        }
        const auto type = type_of(pattern);
        if (names_concept(type)) {
            return render_cpp1_constraint(type,
                type_subject ? subject : "CPP2_TYPEOF(" + subject + ")");
        }
        if (type_subject) {
            return "cpp2::impl::type_is<" + render_cpp1_expression_type(type) + ", " + subject +
                ">()";
        }
        return "cpp2::impl::is<" + render_cpp1_expression_type(type) + ">(" + subject + ")";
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
            for (auto step = 0; step < 8; ++step) {
                const auto* found = declaration_of(type);
                if (found == nullptr || found->kind != scope_model::entry_kind::type ||
                    found->alias.empty() || found->is_template) {
                    break;
                }
                type = parse_type(found->alias);
            }
            auto text = render_cpp1_expression_type(type);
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
    // arguments that finds an object holding a generic function expression.
    [[nodiscard]] auto holds_generic_function(const expression& node) const -> bool {
        if (options_.scopes == nullptr || node.kind != expression_kind::name ||
            last_separator(node) || !has_template_arguments(node) ||
            (*tokens_)[node.first].kind != expression_token_kind::identifier) {
            return false;
        }
        const auto* found = options_.scopes->lookup(token(node.first), options_.point);
        if (found != nullptr) found = options_.scopes->resolve(*found);
        return found != nullptr && found->holds_generic_function;
    }

    // Whether the qualifier of `node`, which ends at `separator`, names a
    // class: a type or a type template parameter this translation unit
    // declares, or a name with template arguments, which no namespace has.
    [[nodiscard]] auto qualifier_names_class(const expression& node, std::size_t separator) const
        -> bool {
        const auto qualifier = parse_dependent_type(*tokens_, node.first, separator,
                                                    options_.scopes, options_.point, {},
                                                    type_options());
        if (qualifier.kind != type_kind::name) return false;
        if (std::ranges::any_of(qualifier.components, &type_name_component::has_arguments)) {
            return true;
        }
        const auto* found = declaration_of(qualifier);
        return found != nullptr && (found->kind == scope_model::entry_kind::type ||
            (found->kind == scope_model::entry_kind::template_parameter && found->type.empty()));
    }

    // Whether the qualifier of `node`, which ends at `separator`, names the
    // declared type of the receiver `object` and no declaration here, as a type
    // from a `.h2` header, which is a class whose function may be static.
    [[nodiscard]] auto qualifier_names_unknown_receiver_type(
        const expression& node, std::size_t separator, const expression& object) const -> bool {
        const auto* type = receiver_type(object);
        if (type == nullptr || type->kind != type_kind::name) return false;
        const auto qualifier = parse_dependent_type(*tokens_, node.first, separator,
                                                    options_.scopes, options_.point, {},
                                                    type_options());
        const auto spelling = [](const type_id& value) {
            auto text = render_cpp1_expression_type(value);
            return text.starts_with("::") ? text.substr(2) : text;
        };
        return qualifier.kind == type_kind::name && declaration_of(qualifier) == nullptr &&
            spelling(qualifier) == spelling(*type);
    }

    // The Cpp1 type that the subject of an `is` or `inspect` names when it is
    // visibly a type: a fundamental type, a template type parameter, or a type
    // this translation unit declares or an alias of one, plainly or qualified.
    [[nodiscard]] auto subject_type(const expression& node) const -> std::optional<std::string> {
        if (node.kind != expression_kind::name) return std::nullopt;
        const auto type = type_of(node);
        const auto* found = declaration_of(type);
        if (type.kind == type_kind::fundamental || names_type(node) ||
            (found != nullptr && found->kind == scope_model::entry_kind::template_parameter &&
             found->type.empty())) {
            return render_cpp1_expression_type(type);
        }
        return std::nullopt;
    }

    // The typed value `:T = items`: `T{items}`, or `std::type_identity_t<T>{items}`
    // when `T` is not a name or a simple type specifier, such as `char const*`.
    static auto value_initialized(const type_id& type, const std::string& items = {})
        -> std::string {
        const auto spelling = render_cpp1_expression_type(type);
        return (type.kind == type_kind::name || is_simple_type_specifier(type, true)
                    ? spelling : "std::type_identity_t<" + spelling + ">") +
            "{" + items + "}";
    }

    // The typed value `:T = x` of one value `x`, rendered as `rendered`:
    // `cpp2::impl::braced<T>(x)` when `T{x}` could take an `x` that is
    // already a `T` as an initializer_list's element, else `T{x}`.
    auto one_value_initialized(const type_id& type, const expression& value,
                               const std::string& rendered) -> std::string {
        if (value_initializes_through_braced(type, *tokens_, value, options_.scopes,
                                             options_.point)) {
            return "cpp2::impl::braced<" + render_cpp1_expression_type(type) + ">(" + rendered +
                ")";
        }
        return value_initialized(type, rendered);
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
    // cannot hold a lambda that captures, so a value holding one has no
    // assertion, and only the Cpp1 initialization rejects it.
    auto returned_alternative(const expression& value, const type_id& type) -> std::string {
        auto result = std::string{};
        if (!holds_capture(value)) {
            // The checks of the value are unevaluated, where a UFCS call cannot capture.
            ++requirements_;
            ++one_line_;
            const auto checked = alternative_value(value, type);
            --one_line_;
            --requirements_;
            result = "static_assert(requires { " + checked + "; }, \"" +
                std::string{inspect_value_message} + "\"); ";
        }
        return result + "return " + alternative_value(value, type) + ";";
    }

    // The compile-time condition that one of `patterns` may match a subject of
    // its type, unless every one may: a test of a concept holds, and any other
    // test is not `std::false_type`. A value holding a lambda that captures,
    // which `decltype` cannot hold, may match.
    auto applicable(const std::vector<const expression*>& patterns, const std::string& subject)
        -> std::string {
        auto result = std::string{};
        for (const auto* pattern : patterns) {
            if (pattern->kind != expression_kind::sequence && holds_capture(*pattern)) return {};
            const auto test = render_is(subject, *pattern);
            result += (result.empty() ? "" : " || ") +
                (pattern->kind == expression_kind::sequence && names_concept(type_of(*pattern))
                     ? test : "!std::is_same_v<decltype(" + test + "), std::false_type>");
        }
        return result;
    }

    [[nodiscard]] auto type_options() const -> type_parse_options {
        return {.type_operators = options_.experiments.enabled("type-operators")};
    }

    [[nodiscard]] auto type_of(const expression& node) const -> type_id {
        return with_declared_types(parse_dependent_type(*tokens_, node.first, node.last,
            options_.scopes, options_.point, options_.dependent_names, type_options()), options_);
    }

    // An immediately invoked lambda, capturing by reference in a function,
    // testing each alternative in order, as
    // independent `if`s: an alternative whose value is invalid or not
    // convertible to the result type, or (with the `patterns` experiment) whose
    // guard fails, falls through to the next. The lambda ends in
    // `std::terminate()` unless an alternative matches anything. The subject is
    // unused when every alternative is a wildcard. A subject that is visibly a
    // type is tested as the type, as `T is X` is.
    auto render_inspect(const expression& node) -> std::string {
        const auto patterns = options_.experiments.enabled("patterns");
        const auto qualifier = std::string{token(node.first + 1) == "constexpr" ? "constexpr " : ""};
        const auto result_type = type_of(node.children[1]);
        const auto type = render_cpp1_expression_type(result_type);
        const auto type_subject = subject_type(node.children[0]);
        const auto subject = type_subject.value_or("__cpp2_expr");
        // In the unevaluated copy of an enclosing alternative's value, an
        // inspect is its subject and a prvalue of its result type, so each
        // nested inspect is rendered once.
        if (one_line_ > 0) {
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
        // crashes Clang 20. A constexpr subject is a copy, since a reference to
        // a temporary or a local is not a constant expression.
        const auto argument = !type_subject && qualifier.empty();
        const auto argument_text = argument ? render(node.children[0]) : std::string{};
        const auto generic = argument && (!subject_typed_by_copy(node.children[0]) ||
            (argument_text.find("CPP2_UFCS") != std::string::npos &&
             (options_.scopes == nullptr || options_.scopes->in_template(options_.point))));
        // The type's copy of the subject is on the inspect's first line.
        ++one_line_;
        const auto typed_text = argument && !generic ? render(node.children[0]) : std::string{};
        --one_line_;
        auto result = "[" + capture_default() + "] (" +
            (!argument ? std::string{} : generic ? "[[maybe_unused]] auto&& __cpp2_expr"
                : "[[maybe_unused]] decltype((" + typed_text + "))&& __cpp2_expr") + ") -> " +
            (generic ? "decltype(auto) { return [&] () -> " + type + " {" : type + " {");
        ++inspect_bodies_;
        if (!type_subject && !argument) {
            result += " [[maybe_unused]] constexpr auto __cpp2_expr = " + render(node.children[0]) + ";";
        }
        auto wildcard = false;
        for (auto index = std::size_t{2}; index < node.children.size(); ++index) {
            const auto& alternative = node.children[index];
            const auto& pattern = alternative.children[0];
            const auto parts = inspect_alternative_of(*tokens_, alternative);
            const auto names = patterns ? bound_names(parts) : std::vector<std::string>{};
            bound_names_.insert(bound_names_.end(), names.begin(), names.end());
            result += leading(alternative.first);
            if (pattern.kind == expression_kind::sequence && raw(pattern) == "_" &&
                (!patterns || (parts.matches_anything() && names.empty()))) {
                result += returned_alternative(*parts.value, result_type);
                bound_names_.resize(bound_names_.size() - names.size());
                wildcard = true;
                break;
            }
            const auto returns = returned_alternative(*parts.value, result_type);
            const auto guard = parts.guard != nullptr ? render(*parts.guard) : std::string{};
            bound_names_.resize(bound_names_.size() - names.size());
            // An alternative whose patterns cannot match a subject of its type
            // is left out, its guard and value included. The tests of a type
            // subject, and of `inspect constexpr`, are constant, and leave it
            // out themselves.
            const auto test_qualifier = type_subject ? std::string{"constexpr "} : qualifier;
            const auto applies = !test_qualifier.empty() ? std::string{}
                : !patterns ? applicable({&pattern}, subject)
                : parts.wildcard ? std::string{}
                : applicable(parts.patterns, subject);
            const auto open_applies = applies.empty()
                ? std::string{} : "if constexpr( " + applies + " ) { ";
            const auto close_applies = open_applies.empty() ? "" : " }";
            if (!patterns) {
                result += open_applies + "if " + test_qualifier + "(" +
                    render_is(subject, pattern, type_subject.has_value()) + ") { " +
                    returns + " }" + close_applies;
                continue;
            }
            const auto [condition, bindings] =
                pattern_branch(parts, subject, type_subject.has_value());
            result += open_applies;
            result += condition.empty() ? "{ " : "if " + test_qualifier + "(" + condition + ") { ";
            // An alternative whose bindings are invalid for the subject's type,
            // and whose test then fails, is left out.
            const auto valid_bindings = binding_guards(parts, subject);
            // A tuple pattern is left out where the subject is not a type that
            // a structured binding takes apart, so it is not the wildcard.
            const auto takes_apart = parts.destructuring != nullptr &&
                matched_value(parts, subject) == subject;
            for (const auto& valid : valid_bindings) result += "if constexpr( " + valid + " ) ";
            if (!valid_bindings.empty()) result += "{ ";
            result += bindings;
            result += guard.empty() ? returns : "if (" + guard + ") { " + returns + " }";
            result += valid_bindings.empty() ? " }" : " } }";
            result += close_applies;
            if (parts.matches_anything() && !takes_apart) {
                wildcard = true;
                break;
            }
        }
        if (!wildcard) result += " std::terminate();";
        --inspect_bodies_;
        result += leading(node.last - 1) + "}(";
        // The subject is evaluated after the alternatives, on its own lines:
        // the text has its line breaks there, but not those after it.
        auto after = std::size_t{0};
        for (auto index = node.children[0].last; index < node.last; ++index) {
            after += static_cast<std::size_t>(std::ranges::count((*tokens_)[index].leading, '\n'));
        }
        const auto subject_text = argument_text.empty() || after == 0
            ? argument_text
            : std::string{line_back_prefix} + std::to_string(after) + " " + argument_text + " " +
                std::string{line_ahead_prefix} + std::to_string(after);
        return generic ? result + "); }(" + subject_text + ")" : result + subject_text + ")";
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

    // Whether the unevaluated copy of `node` holds a comprehension or a
    // function expression that may capture, which render as capturing lambdas.
    [[nodiscard]] auto holds_capture(const expression& node) const -> bool {
        return holds_capture(*tokens_, node.first, node.last);
    }

    // Whether tokens [first, last), or an interpolation in one of them, hold
    // a comprehension or a function expression that may capture, other than
    // in the alternatives of an inspect, which the unevaluated copy leaves out.
    [[nodiscard]] auto holds_capture(const std::vector<expression_token>& tokens,
                                     std::size_t first, std::size_t last) const -> bool {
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
                (options_.capture_free_lambdas == nullptr ||
                 !options_.capture_free_lambdas->contains(value.text))) {
                return true;
            }
            if (value.kind != expression_token_kind::string) continue;
            for (const auto& nested : interpolated_expressions(value.text)) {
                const auto parsed = parse_expression_text(nested);
                if (holds_capture(parsed.tokens, 0, parsed.tokens.size())) return true;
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
            : "cpp2::impl::bound_value<" + render_cpp1_expression_type(type) + ">(" + subject +
                ")";
    }

    // The compile-time conditions, nested in turn, under which an
    // alternative's bindings are valid: in a template the subject may not
    // convert to the tested type (`bound_value` is invalid or yields
    // `nonesuch`), may fail statically every test of the types and concepts
    // whose binding is the subject, or may not be a type that a structured
    // binding takes apart.
    auto binding_guards(const inspect_alternative& parts, const std::string& subject)
        -> std::vector<std::string> {
        if (parts.destructuring == nullptr && parts.binding == nullptr) return {};
        const auto matched = matched_value(parts, subject);
        if (matched != subject) {
            return {"requires{" + matched + ";}",
                    "!std::is_same_v<CPP2_TYPEOF((" + matched + ")), cpp2::nonesuch_>"};
        }
        auto result = std::vector<std::string>{};
        if (parts.destructuring != nullptr) {
            result.push_back("cpp2::impl::destructurable<CPP2_TYPEOF(" + matched + "), " +
                             std::to_string(parts.destructuring->children.size()) + ">");
        }
        return result;
    }

    // The condition and the bindings of an `is` alternative under the
    // `patterns` experiment, `is T(a, _) | U as c`, testing the value that
    // `subject` names, or the type when `type_subject`; the condition is empty
    // for `_` and a tuple pattern.
    auto pattern_branch(const inspect_alternative& parts, const std::string& subject,
                        bool type_subject = false)
        -> std::pair<std::string, std::string> {
        auto condition = std::string{};
        if (!parts.wildcard) {
            for (const auto* pattern : parts.patterns) {
                condition += (condition.empty() ? "" : " || ") +
                    render_is(subject, *pattern, type_subject);
            }
        }
        const auto matched = matched_value(parts, subject);
        auto bindings = std::string{};
        if (parts.destructuring != nullptr) {
            auto names = std::string{};
            auto unused = 0;
            for (const auto& item : parts.destructuring->children) {
                const auto name = token(item.first);
                names += (names.empty() ? "" : ", ") +
                    (name == "_" ? "__cpp2_unused_" + std::to_string(unused++)
                                 : cpp1_identifier(name));
            }
            bindings += "[[maybe_unused]] auto&& [" + names + "] = " + matched + "; ";
        }
        if (parts.binding != nullptr) {
            bindings += "[[maybe_unused]] auto&& " + cpp1_identifier(token(parts.binding->first)) +
                " = " + matched + "; ";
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
            return text.substr(1, text.size() - 2);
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
                ")";
        }
        return verbatim(node, render_list_items(node));
    }

    // The items of the group `node`. Cpp2 has no comma operator, so a list
    // inside a list is a nested initializer: `(("a", 1), ("b", 2))` is
    // `{{"a", 1}, {"b", 2}}`, and `((xs...))` is `{{xs...}}`.
    auto render_list_items(const expression& node) -> std::vector<std::string> {
        auto texts = render_children(node);
        for (std::size_t index = 0; index < node.children.size(); ++index) {
            const auto& child = node.children[index];
            auto& text = texts[index];
            const auto open = text.find('(');
            if (is_list_group(*tokens_, child) && !child.children.empty() &&
                open != std::string::npos && text.back() == ')') {
                text[open] = '{';
                text.back() = '}';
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

    // `x.f(args)` calls a member `f` if there is one, else `f(x, args)`. Only
    // the member can be meant when `f` finds an object whose initializer this
    // is (#550, #863, #864), or a local of a function outside the enclosing
    // function expression, which cannot name it, or when `f<T>` names an
    // object, which is not a template (#889), or when `f` finds member
    // functions with `this` of an enclosing type or a base that is not
    // dependent, none of which takes `x, args`: `f(x, args)` could only call
    // one of them.
    [[nodiscard]] auto call_kind_of(const expression& node) const -> call_kind {
        const auto& callee = node.children.front();
        if (callee.kind != expression_kind::member || token(callee.op) != "." ||
            token(node.op) != "(") {
            return call_kind::ordinary;
        }
        const auto& member = callee.children[1];
        const auto templated = member.kind == expression_kind::name &&
            !last_separator(member) && has_template_arguments(member);
        // A support name, and a qualified name that lookup can resolve, is
        // called directly, not through a lambda, and so is `f(x, args)` for a
        // receiver of fundamental type.
        if (options_.member_calls && !names_support(member) &&
            (options_.scopes == nullptr || !last_separator(member))) {
            if (fundamental_receiver(callee.children[0])) return call_kind::ufcs;
            return templated ? call_kind::member_template : call_kind::member;
        }
        if (options_.scopes == nullptr || member.kind != expression_kind::name ||
            last_separator(member)) {
            return call_kind::ufcs;
        }
        if (member.last != member.first + 1 && !templated) return call_kind::ufcs;
        const auto* found = options_.scopes->lookup(token(member.first), options_.point);
        if (found == nullptr) return call_kind::ufcs;
        if (options_.scopes->under_initialization(*found, options_.point) ||
            options_.scopes->outside_function_expression(*found, options_.point)) {
            return templated ? call_kind::member_template : call_kind::member;
        }
        found = options_.scopes->resolve(*found);
        using kind = scope_model::entry_kind;
        if (templated && !found->is_template &&
            (found->kind == kind::object || found->kind == kind::parameter ||
             found->kind == kind::statement_parameter)) {
            return call_kind::member_template;
        }
        const auto expands = std::any_of(node.children.begin() + 1, node.children.end(),
            [&](const expression& argument) {
                return argument.kind == expression_kind::postfix && token(argument.op) == "...";
            });
        // Cpp1 lookup of `f(x, args)` skips a dependent base.
        if (!expands && options_.scopes->no_member_takes(*found, node.children.size()) &&
            !options_.scopes->in_dependent_base(token(member.first), options_.point) &&
            hidden_free_function(node).empty()) {
            return templated ? call_kind::member_template : call_kind::member;
        }
        return call_kind::ufcs;
    }

    // The qualified name of the namespace's function `f` that the member
    // functions of an enclosing type hide from the fallback `f(x, args)` of
    // the call `x.f(args)` when none of them takes `x, args`, else empty; and
    // empty when `x` is `this` or of a type declared here that has a member
    // `f`, which the call calls.
    [[nodiscard]] auto hidden_free_function(const expression& node) const -> std::string {
        const auto& member = node.children.front().children[1];
        if (options_.scopes == nullptr || !options_.point.valid() ||
            member.kind != expression_kind::name || last_separator(member)) {
            return {};
        }
        const auto& scopes = *options_.scopes;
        const auto name = token(member.first);
        const auto* found = scopes.lookup(name, options_.point);
        if (found != nullptr) found = scopes.resolve(*found);
        const auto expands = std::any_of(node.children.begin() + 1, node.children.end(),
            [&](const expression& argument) {
                return argument.kind == expression_kind::postfix && token(argument.op) == "...";
            });
        if (found == nullptr || expands || !scopes.no_member_takes(*found, node.children.size()) ||
            scopes.in_dependent_base(name, options_.point)) {
            return {};
        }
        const auto& object = node.children.front().children[0];
        if (object.kind == expression_kind::name && object.last == object.first + 1 &&
            token(object.first) == "this") {
            return {};
        }
        if (const auto* type = receiver_type(object); type != nullptr) {
            const auto* declared = declaration_of(*type);
            const auto* own = declared == nullptr ? nullptr : scopes.member(*declared, name);
            if (own != nullptr && own->kind == scope_model::entry_kind::function) return {};
        }
        const auto* outermost = scopes.enclosing_type(options_.point);
        for (const auto* outer = outermost; outer != nullptr;
             outer = scopes.enclosing_type({outer->scope, outer->ordinal})) {
            outermost = outer;
        }
        if (outermost == nullptr) return {};
        const auto* hidden = scopes.lookup(name, {outermost->scope, outermost->ordinal});
        if (hidden != nullptr) hidden = scopes.resolve(*hidden);
        return hidden != nullptr && hidden->kind == scope_model::entry_kind::function
            ? scopes.qualified_name(*hidden) : std::string{};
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
            return value->kind == expression_kind::name && value->last == value->first + 1 &&
                std::ranges::find(options_.fundamental_names, token(value->first)) !=
                    options_.fundamental_names.end();
        }
        const auto* type = receiver_type(*value);
        return type != nullptr && type->kind == type_kind::fundamental;
    }

    // The declared type, without `const`, of the object, parameter or value
    // template parameter that the receiver `node`, a name, finds.
    [[nodiscard]] auto receiver_type(const expression& node) const -> const type_id* {
        if (options_.scopes == nullptr || node.kind != expression_kind::name ||
            node.last != node.first + 1) {
            return nullptr;
        }
        const auto* found = options_.scopes->lookup(token(node.first), options_.point);
        if (found != nullptr) found = options_.scopes->resolve(*found);
        using kind = scope_model::entry_kind;
        if (found == nullptr ||
            (found->kind != kind::object && found->kind != kind::parameter &&
             found->kind != kind::statement_parameter && found->kind != kind::template_parameter)) {
            return nullptr;
        }
        return found->type.kind == type_kind::constant && !found->type.children.empty()
            ? &found->type.children.front() : &found->type;
    }

    // Whether the name `member` of `x.member(args)` is a support name or a
    // fundamental alias, which is never a member.
    [[nodiscard]] auto names_support(const expression& member) const -> bool {
        if (member.kind != expression_kind::name) return false;
        if (is_fundamental_type_keyword(token(member.first))) return member.last == member.first + 1;
        return is_support_name(token(member.first)) &&
            (member.last == member.first + 1 || token(member.first + 1) == "<");
    }

    // `CPP2_UFCS(f)(x)(args)`, with `_TEMPLATE` for template arguments,
    // `_MOVE` or `_FORWARD` when `f` names a local at its last use, and
    // `_NONLOCAL` outside function bodies and in requires-expressions, where
    // it is constrained. A qualified name names a non-member, `x.N::f(args)`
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
            // and `123.u8()` is `cpp2::u8(123)`.
            object = receiver(callee.children[0]);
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
            // Where the call is a member call, so is one of overloads of both kinds;
            // `x.N::template f<T>()`, since `x` may be dependent.
            if (separator && (overloads == receiver_kind::all ||
                              (overloads == receiver_kind::some && options_.member_calls) ||
                              (overloads == receiver_kind::unknown &&
                               (names_base_member(member, *separator) ||
                                qualifier_names_class(member, *separator))))) {
                const auto last = name.substr(end + 2);
                if (last.find('<') != std::string::npos && !last.starts_with("template ")) {
                    name.insert(end + 2, "template ");
                }
                return object + "." + name + "(" + call_arguments(node, false) + ")";
            }
            // Member and non-member overloads, or a class this translation unit
            // does not declare: the call tries each, as upstream. A name
            // that already has `template`, after a dependent qualifier, needs
            // it in both calls.
            if (overloads == receiver_kind::some ||
                (overloads == receiver_kind::unknown && separator &&
                 qualifier_names_unknown_receiver_type(member, *separator,
                                                       callee.children[0]))) {
                const auto qualifier = name.substr(0, end);
                const auto nonlocal = options_.nonlocal || requirements_ > 0 ? "_NONLOCAL" : "";
                return (has_template_arguments(member, *separator) &&
                                !name.substr(end + 2).starts_with("template ")
                            ? "CPP2_UFCS_QUALIFIED_TEMPLATE" + std::string{nonlocal} + "((" +
                                  qualifier + "::), " + name.substr(end + 2) + ")"
                            : "CPP2_UFCS" + std::string{nonlocal} + "(" + name + ")") +
                    "(" + object + ")(" + call_arguments(node, true) + ")";
            }
            if (support || token(member.first) == "::" || separator ||
                options_.member_calls) {
                return (support ? "cpp2::" : "") + name + "(" + object +
                    after_object(call_arguments(node, true)) + ")";
            }
        }
        if (is_allocation(member) || has_template_arguments(member)) macro += "_TEMPLATE";
        if (options_.nonlocal || requirements_ > 0) macro += "_NONLOCAL";
        else if (member.last == member.first + 1) {
            if (const auto* use = last_use_at(member.first)) {
                macro += use->kind == last_use_kind::forward ? "_FORWARD" : "_MOVE";
            }
        }
        auto call = macro + "(" + name + ")(" + object + ")(" + call_arguments(node, true) + ")";
        // The fallback finds a namespace's function that a member hides
        // through a using-declaration in a block around the call.
        if (const auto hidden = hidden_free_function(node); !hidden.empty()) {
            const auto nonlocal = options_.nonlocal || requirements_ > 0;
            return std::string{nonlocal ? "[]" : "[&]"} + "() -> decltype(auto) { using " +
                hidden + "; return " + call + "; }()";
        }
        return call;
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
        return breaks + splice(node.op + 1, end, node.children, texts);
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
                keyword(callee.children.front().first) == "type") {
                return render(callee.children.front());
            }
            // `l<T>(args)` calls the `operator()` template of the generic
            // function expression that the object `l` holds.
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
            texts[1] = render_cpp1_expression_type(type_of(node.children[1]));
        }
        // `type_of(x)` is the macro `CPP2_TYPEOF(x)`.
        if (texts.front() == "CPP2_TYPEOF" && texts.size() == 2) {
            texts[1] = macro_argument(texts[1]);
        }
        // Cpp1 calls do not allow a trailing comma.
        if (has_trailing_comma(node)) {
            return splice(node.first, node.last - 2, node.children, texts) + ")";
        }
        return verbatim(node, texts);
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
            return splice(node.first, node.last - 2, node.children, texts) + "]";
        }
        return verbatim(node, texts);
    }

    // A single-index subscript is bounds checked, as upstream.
    auto render_subscript(const expression& node) -> std::string {
        if (!checks(options_.check_subscripts) || node.children.size() != 2) {
            return unchecked_subscript(node);
        }
        // `xs...[0]` indexes a pack (C++26), which is not a subscript.
        if (token(node.op - 1) == "...") return unchecked_subscript(node);
        const auto& index = node.children[1];
        const auto literal = is_integer_literal_node(index);
        return std::string{literal ? "CPP2_ASSERT_IN_BOUNDS_LITERAL(" : "CPP2_ASSERT_IN_BOUNDS("} +
            macro_argument(receiver(node.children.front())) + ", " +
            macro_argument(render(index)) + ")";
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
        return is_cpp2_support_name(name, options_.experiments);
    }

    [[nodiscard]] auto is_integer_literal_node(const expression& node) const -> bool {
        return node.kind == expression_kind::literal && node.last == node.first + 1 &&
            is_integer_literal(token(node.first));
    }

    auto checked_denominator(std::string_view numerator, const expression& denominator,
                             std::string_view text) -> std::string {
        const auto literal = is_integer_literal_node(denominator);
        return std::string{literal ? "CPP2_ASSERT_NOT_ZERO_LITERAL" : "CPP2_ASSERT_NOT_ZERO"} +
            "(CPP2_TYPEOF(" + macro_argument(std::string{numerator}) + ")," +
            macro_argument(std::string{text}) + ")";
    }

    // Whether `node`, with experiment `nonnegative-literal-comparisons`, is a decimal literal
    // without a `u` suffix, which converts to either signedness without changing its value.
    [[nodiscard]] auto either_sign_literal(const expression& node) const -> bool {
        if (!options_.experiments.enabled("nonnegative-literal-comparisons") ||
            node.kind != expression_kind::literal || node.last != node.first + 1) {
            return false;
        }
        const auto digits = token(node.first);
        return is_integer_literal(digits) && digits.find_first_of("uU") == std::string_view::npos &&
            (digits.size() == 1 || digits.front() != '0');
    }

    // `a < b` is `cpp2::impl::cmp_less(a,b)`, which rejects mixed-sign integers (safety.md).
    // A comparison with an `either_sign_literal` is `cmp_less_literal(a,b)`, which
    // rejects only `bool` operands.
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
            if (op == "==" || !checks(options_.check_comparisons)) {
                return lhs + op + breaks + rhs;
            }
            const auto literal = either_sign_literal(node.children[index - 1]) ||
                either_sign_literal(node.children[index]);
            auto left = lhs;
            auto right = rhs;
            if (zero(node.children[index], rhs)) right = "cpp2::impl::zero";
            else if (zero(node.children[index - 1], lhs)) left = "cpp2::impl::zero";
            return std::string{op == "<" ? "cpp2::impl::cmp_less" : op == "<=" ? "cpp2::impl::cmp_less_eq"
                : op == ">" ? "cpp2::impl::cmp_greater" : "cpp2::impl::cmp_greater_eq"} +
                (literal ? "_literal(" : "(") + left + "," + breaks + right + ")";
        };
        if (node.children.size() == 2) {
            if (kinds == "e" || !checks(options_.check_comparisons)) return std::nullopt;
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
            return zero(node.children[index], texts[index]) ||
                either_sign_literal(node.children[index]);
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

    [[nodiscard]] auto known_integer(const expression& node) const -> bool {
        return integer_knowledge{*tokens_, options_.scopes, options_.point, bound_names_, 0,
                                 &options_.integer_captures}
            .known(node);
    }

    // `a + b - c` on known integers is `cpp2::checked_sub(cpp2::checked_add(a, b), c)`,
    // folding from the left. An operand that is not a known integer, and the
    // operators after it, keep the plain operator. `/` and `%` are
    // `cpp2::checked_div` and `cpp2::checked_mod`, which check `MIN / -1`, around
    // the division check; with an integer literal divisor, which is not `-1`,
    // they keep the plain operator and the result stays a known integer. A
    // chain of literals alone is a constant and is left unchanged.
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
        auto known = std::vector<bool>{};
        for (const auto& child : node.children) known.push_back(known_integer(child));
        auto result = texts.front();
        auto result_known = known.front();
        auto checked = false;
        for (auto index = std::size_t{1}; index < node.children.size(); ++index) {
            const auto op = binary_operator(*tokens_, node, index);
            const auto& operand = node.children[index];
            auto text = texts[index];
            if ((op == "/" || op == "%") && checks(options_.check_division_by_zero) &&
                !options_.constant) {
                text = checked_denominator(result, operand, text);
            }
            const auto divides = (op == "/" || op == "%") && !is_integer_literal_node(operand);
            if (result_known && known[index] && (op == "+" || op == "-" || op == "*" || divides)) {
                result = std::string{op == "+" ? "cpp2::checked_add(" : op == "-"
                    ? "cpp2::checked_sub(" : op == "*" ? "cpp2::checked_mul("
                    : op == "/" ? "cpp2::checked_div(" : "cpp2::checked_mod("} + result + ", " +
                    operator_line_breaks(node, index) + text + ")";
                checked = true;
                continue;
            }
            result += leading(node.children[index - 1].last) + op + leading(operand.first) + text;
            result_known = result_known && known[index];
        }
        if (!checked) return std::nullopt;
        return result;
    }

    auto render_binary(const expression& node) -> std::string {
        auto texts = render_children(node);
        if (auto chain = render_comparison_chain(node, texts)) return *std::move(chain);
        if (checks(options_.check_arithmetic)) {
            if (auto chain = render_checked_arithmetic(node, texts)) return *std::move(chain);
        }
        if (checks(options_.check_division_by_zero) && !options_.constant) {
            // The numerator is everything before the operator: `a * b / c` divides `a * b`.
            auto numerator = texts.front();
            for (auto index = std::size_t{1}; index < node.children.size(); ++index) {
                const auto op = token(node.children[index - 1].last);
                const auto denominator = texts[index];
                if (op == "/" || op == "%") {
                    texts[index] = checked_denominator(numerator, node.children[index], denominator);
                }
                numerator += " " + std::string{op} + " " + denominator;
            }
        }
        return verbatim(node, texts);
    }

    auto render_assignment(const expression& node) -> std::string {
        const auto& target = node.children[0];
        const auto& value = node.children[1];
        const auto op = token(node.op);
        if (op == "=" && target.kind == expression_kind::name && target.last == target.first + 1) {
            // `_ = value`, as a loop's `next` clause, discards `value`.
            if (token(target.first) == "_") return "static_cast<void>(" + render(value) + ")";
            if (const auto* parameter = wrapped(token(target.first))) {
                const auto name = std::string{token(target.first)};
                auto text = render(value);
                const auto reassigned = !parameter->out && !constructs(target.first);
                // `x = ()` default-constructs rather than copying a temporary.
                if (!reassigned && value.kind == expression_kind::group && value.children.empty()) {
                    return cpp1_identifier(name) + ".construct()";
                }
                // A later `(x)` assigns as any other target's does,
                // `cpp2::impl::assign_one(x.value(), x)`.
                if (reassigned && value.kind == expression_kind::group && !is_list_value(value) &&
                    !is_literal_value(*tokens_, value, options_.scopes, options_.point)) {
                    return "cpp2::impl::assign_one(" + cpp1_identifier(name) + ".value(), " +
                        operator_line_breaks(node, 1) + inner(value) + ")";
                }
                // One value `x` or `(x)` that may be a `T` constructs as
                // `x: T = x` does, `cpp2::impl::braced<T>(x)`.
                if (!reassigned && !parameter->type.empty() && parameter->entry != nullptr &&
                    initializes_through_braced(parameter->entry->type, *tokens_, value,
                                               options_.scopes, options_.point)) {
                    if (value.kind == expression_kind::group) text = text.substr(1, text.size() - 2);
                    return cpp1_identifier(name) + ".construct_from([&]{ return " +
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
                        (value.kind == expression_kind::group ? text.substr(1, text.size() - 2)
                                                              : text) + "}";
                }
                // The value keeps the line breaks before it.
                text = operator_line_breaks(node, 1) + text;
                if (!reassigned && !parameter->type.empty() &&
                    (value.kind == expression_kind::group || constant)) {
                    return cpp1_identifier(name) + ".construct_from([&]{ return " + text + "; })";
                }
                return cpp1_identifier(name) +
                    (reassigned ? ".value() = " + text : ".construct(" + text + ")");
            }
        }
        auto texts = std::vector<std::string>{render_lvalue(target), render(value)};
        if (checks(options_.check_division_by_zero) && (op == "/=" || op == "%=")) {
            texts[1] = checked_denominator(texts[0], value, texts[1]);
        }
        const auto divides = (op == "/=" || op == "%=") && !is_integer_literal_node(value);
        if (checks(options_.check_arithmetic) && (op == "+=" || op == "-=" || op == "*=" || divides) &&
            known_integer(target) && known_integer(value)) {
            return std::string{op == "+=" ? "cpp2::checked_add_assign(" : op == "-="
                ? "cpp2::checked_sub_assign(" : op == "*=" ? "cpp2::checked_mul_assign("
                : op == "/=" ? "cpp2::checked_div_assign(" : "cpp2::checked_mod_assign("} +
                texts[0] + ", " + texts[1] + ")";
        }
        // An assignment from a list, `v = (1, 2)`, `v = ()` or `v = ((1, 2))`, to
        // any target assigns a value of the target's type, `CPP2_TYPEOF(v){1, 2}`,
        // so `()` assigns the default value rather than what `{}` converts to,
        // except that a target declared with a Cpp2 type without an assignment
        // from itself takes the braced list `{1, 2}` by a converting assignment.
        // One value, `v = (x)`, is `cpp2::impl::assign_one(v, x)`, and a constant
        // assigned to a target not declared with a Cpp2 type `{x}`, whose
        // narrowing checks its value. `v: T = (1, 2)` is a declaration.
        if (op == "=" && value.kind == expression_kind::group &&
            (target.first == 0 || token(target.first - 1) != ":")) {
            const auto* type = target_cpp2_type(target);
            if (is_list_value(value)) {
                texts[1] = type == nullptr || assigned_from_itself(*type)
                    ? "CPP2_TYPEOF(" + texts[0] + "){" + inner(value) + "}"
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
                                   : cpp2_type(parse_type(type->name), {type->scope, type->ordinal});
        }
        const auto* found = assigned_object(target);
        return found == nullptr ? nullptr : cpp2_type(found->type, {found->scope, found->ordinal});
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
        for (auto depth = 0; depth < 8; ++depth) {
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
            type = parse_type(named->alias);
            point = {named->scope, named->ordinal};
        }
        return nullptr;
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

lazy_objects_scope::lazy_objects_scope(std::vector<lazy_object> objects)
    : objects_{std::move(objects)}, previous_{current_lazy_objects} {
    current_lazy_objects = &objects_;
}

lazy_objects_scope::~lazy_objects_scope() { current_lazy_objects = previous_; }

runtime_checks_scope::runtime_checks_scope(runtime_checks checks)
    : checks_{checks}, previous_{current_runtime_checks} {
    if (previous_ != nullptr) {
        checks_.division_by_zero = checks_.division_by_zero && previous_->division_by_zero;
        checks_.subscripts = checks_.subscripts && previous_->subscripts;
        checks_.null_dereference = checks_.null_dereference && previous_->null_dereference;
        checks_.comparisons = checks_.comparisons && previous_->comparisons;
        checks_.arithmetic = checks_.arithmetic && previous_->arithmetic;
    }
    current_runtime_checks = &checks_;
}

runtime_checks_scope::~runtime_checks_scope() { current_runtime_checks = previous_; }

experiments_scope::experiments_scope(experiment_set experiments)
    : experiments_{experiments}, previous_{current_experiments} {
    if (previous_ != nullptr) experiments_.enable(*previous_);
    current_experiments = &experiments_;
}

experiments_scope::~experiments_scope() { current_experiments = previous_; }

auto render_cpp1_expression(std::string_view text, cpp1_expression_options options) -> std::string {
    if (const auto* experiments = current_experiments) options.experiments.enable(*experiments);
    auto parsed = parsed_expression{std::string{text}, options.experiments.enabled("try-operator")};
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
    if (const auto* checks = current_runtime_checks) {
        options.check_division_by_zero = options.check_division_by_zero && checks->division_by_zero;
        options.check_subscripts = options.check_subscripts && checks->subscripts;
        options.check_null_dereference = options.check_null_dereference && checks->null_dereference;
        options.check_comparisons = options.check_comparisons && checks->comparisons;
        options.check_arithmetic = options.check_arithmetic && checks->arithmetic;
    }
    if (const auto* experiments = current_experiments) options.experiments.enable(*experiments);
    options.check_arithmetic =
        options.check_arithmetic && options.experiments.enabled("checked-arithmetic");
    return options;
}

}

auto render_cpp1_expression(const parsed_expression& expression, cpp1_expression_options options)
    -> std::string {
    auto* held_roots = std::exchange(options.held_roots, nullptr);
    const auto applied = applicable(expression, std::move(options));
    if (held_roots != nullptr) {
        return tree_renderer{applied}.render_held(expression.tree(), applied.held_roots_name,
                                                  *held_roots);
    }
    return tree_renderer{applied}.render_parsed(expression.tree());
}

auto is_known_integer(const parsed_expression& expression,
                      const cpp1_expression_options& options) -> bool {
    const auto& tree = expression.tree();
    return integer_knowledge{tree.tokens, options.scopes, options.point, {}, 0,
                             &options.integer_captures}
        .known(tree.root);
}

auto render_cpp1_expression_items(const parsed_expression& expression,
                                  cpp1_expression_options options) -> std::vector<std::string> {
    const auto applied = applicable(expression, std::move(options));
    return tree_renderer{applied}.render_items(expression.tree());
}

auto render_cpp1_condition(const parsed_expression& condition, cpp1_expression_options options,
                           std::string_view name) -> std::vector<cpp1_condition_operand> {
    const auto applied = applicable(condition, std::move(options));
    return tree_renderer{applied}.render_condition(condition.tree(), name);
}

auto render_cpp1_let_else(const parsed_expression& initializer, cpp1_expression_options options,
                          std::string_view name) -> cpp1_condition_operand {
    const auto applied = applicable(initializer, std::move(options));
    return tree_renderer{applied}.render_let_else(initializer.tree(), name);
}


auto parse_dependent_type(const std::vector<expression_token>& tokens, std::size_t first,
                          std::size_t last, const scope_model* scopes, scope_point point,
                          std::vector<std::string> parameters, type_parse_options type_options)
    -> type_id {
    auto type = parse_type(tokens, first, last, type_options);
    // The function template parameters named, which make a function type's
    // parameter `T const&`, as in the function's own declarations.
    auto function_parameters = std::vector<std::string>{};
    for (auto index = first; scopes != nullptr && index < last; ++index) {
        const auto& value = tokens[index];
        if (value.kind != expression_token_kind::identifier) continue;
        const auto* found = scopes->lookup(value.text, point);
        if (is_dependent_scope(found, *scopes, 0) || is_nested_in_template(found, *scopes)) {
            parameters.push_back(value.text);
        }
        if (found != nullptr && scopes->is_function_template_parameter(*found)) {
            function_parameters.push_back(value.text);
        }
    }
    mark_dependent_names(type, parameters);
    mark_dependent_function_parameters(type, function_parameters);
    return type;
}

auto parse_dependent_type(std::string_view text, const scope_model* scopes, scope_point point,
                          std::vector<std::string> parameters, type_parse_options type_options)
    -> type_id {
    const auto parsed = parse_expression_text(text);
    return parse_dependent_type(parsed.tokens, 0, parsed.tokens.size(), scopes, point,
                                std::move(parameters), type_options);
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
// enclosing it, that declares the nested type `name`, which lookup does not
// find, since Cpp1 does not look into a dependent base.
auto dependent_base_declaring(const scope_model& scopes, scope_point point,
                              std::string_view name) -> const type_id* {
    if (scopes.lookup(name, point) != nullptr) return nullptr;
    for (const auto* type = scopes.enclosing_type(point); type != nullptr;
         type = scopes.enclosing_type({type->scope, type->ordinal})) {
        if (type->bases.empty()) continue;
        auto in_template = false;
        for (const auto* outer = type; outer != nullptr && !in_template;
             outer = scopes.enclosing_type({outer->scope, outer->ordinal})) {
            in_template = outer->is_template;
        }
        if (!in_template) return nullptr;
        for (const auto& base : type->bases) {
            if (scopes.base_nested_type(base, name, {type->scope, type->ordinal}) != nullptr) {
                return &base;
            }
        }
    }
    return nullptr;
}

auto declared_types(type_id type,
                    const wrapped_parameter_list& wrapped,
                    const scope_model* scopes, scope_point point, int depth) -> type_id {
    const auto operand = type.kind == type_kind::decltype_of || type.kind == type_kind::cpp1
        ? decltype_operand(type.text) : std::nullopt;
    if (operand) {
        const auto& [name, rest] = *operand;
        auto declared = std::string{};
        if (scopes != nullptr && point.valid()) {
            // A name `x` finds where the type is written.
            const auto* found = scopes->lookup(name, point);
            const auto* declared_type = found == nullptr || depth > 8 ? nullptr : wrapped_type(*found);
            if (declared_type != nullptr) {
                declared = render_cpp1_type(declared_types(*declared_type, {}, scopes,
                                                           {found->scope, found->ordinal},
                                                           depth + 1));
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
        child = declared_types(std::move(child), wrapped, scopes, point, depth);
    }
    for (auto& component : type.components) {
        for (auto& argument : component.arguments) {
            argument = declared_types(std::move(argument), wrapped, scopes, point, depth);
        }
    }
    return type;
}

}

auto with_declared_types(
    type_id type, const wrapped_parameter_list& wrapped)
    -> type_id {
    return declared_types(std::move(type), wrapped, nullptr, {}, 0);
}

auto with_declared_types(type_id type, const cpp1_expression_options& options) -> type_id {
    if (options.scopes != nullptr && options.point.valid()) {
        qualify_dependent_base_types(type, *options.scopes, options.point);
    }
    return declared_types(std::move(type), options.wrapped_parameters, options.scopes,
                          options.point, 0);
}

auto qualify_dependent_base_types(type_id& type, const scope_model& scopes, scope_point point)
    -> void {
    if (type.kind == type_kind::name && !type.is_global && !type.components.empty()) {
        const auto& name = type.components.front().identifier;
        if (const auto* base = dependent_base_declaring(scopes, point, name)) {
            auto scope = *base;
            scope.components.push_back({name, {}, false, false});
            qualify_name(type, name, scope, true);
        }
    }
    for (auto& child : type.children) qualify_dependent_base_types(child, scopes, point);
    for (auto& component : type.components) {
        for (auto& argument : component.arguments) {
            qualify_dependent_base_types(argument, scopes, point);
        }
    }
}

auto qualify_dependent_base_types(ir_program& program, const scope_model& scopes) -> void {
    ir_detail::visit_declarations(program.declarations, [&](ir_declaration& declaration) {
        if (declaration.symbol == invalid_symbol) return;
        const auto point = scopes.inside(declaration.symbol);
        if (!point.valid()) return;
        qualify_dependent_base_types(declaration.type, scopes, point);
        for (auto& parameter : declaration.parameters) {
            qualify_dependent_base_types(parameter.type, scopes, point);
        }
        for (auto& named : declaration.named_returns) {
            qualify_dependent_base_types(named.value.type, scopes, point);
        }
    });
}

auto with_body_expressions(type_id type, const cpp1_expression_options& options) -> type_id {
    if (type.kind == type_kind::decltype_of || type.kind == type_kind::expression) {
        auto body = options;
        body.member_calls = false;
        body.constant = true;
        body.type_argument = type.kind == type_kind::expression;
        if (type.type_operators) body.experiments.enable("type-operators");
        body.dependent_names = type.dependent_names;
        auto result = type_id{};
        result.kind = type_kind::cpp1;
        result.text = render_cpp1_expression(type.text, body);
        result.span = type.span;
        return result;
    }
    for (auto& child : type.children) child = with_body_expressions(std::move(child), options);
    for (auto& component : type.components) {
        for (auto& argument : component.arguments) {
            argument = with_body_expressions(std::move(argument), options);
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
auto names_braced_type(const type_id& type, const scope_model* scopes, scope_point point,
                       int depth) -> bool {
    const auto* core = &type;
    while (core->kind == type_kind::constant && !core->children.empty()) {
        core = &core->children.front();
    }
    if (core->kind == type_kind::decltype_of) return true;
    if (core->kind != type_kind::name || core->components.empty() || depth > 8 ||
        is_arithmetic_type(render_cpp1_type(*core))) {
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
    return entry->alias.empty() ? scopes->declares_list_constructor(*entry)
        : names_braced_type(parse_type(entry->alias), scopes, {entry->scope, entry->ordinal},
                            depth + 1);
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
    return !is_literal_value(tokens, value, scopes, point) &&
        names_braced_type(type, scopes, point, 0);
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

auto is_cpp2_support_name(std::string_view name, const experiment_set& experiments) -> bool {
    return is_cpp2_support_name(name) ||
        (experiments.enabled("checked-arithmetic") &&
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
