#include <cppfrontier/pipeline.hpp>

#include <algorithm>
#include <deque>
#include <limits>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include "brackets.hpp"
#include "ir_walk.hpp"
#include "parser_context.hpp"
#include "scope_model.hpp"

namespace cppfrontier {

namespace {

// A type with `sum_cases`, with the name and symbol of each case.
struct sum_type final {
    symbol_id symbol = invalid_symbol;
    std::string name;
    std::vector<std::pair<std::string, symbol_id>> cases;
    // The cases are members, named `Type::case` in messages.
    bool nested = true;
};

auto sum_types_of(const ir_program& program) -> std::unordered_map<symbol_id, sum_type> {
    auto result = std::unordered_map<symbol_id, sum_type>{};
    ir_detail::visit_declarations(program.declarations, [&](const ir_declaration& declaration) {
        if (declaration.sum_cases.empty()) return;
        auto& type = result[declaration.symbol];
        type.symbol = declaration.symbol;
        type.name = declaration.name;
        for (const auto id : declaration.sum_cases) {
            const auto* found = find_symbol(program, id);
            if (found == nullptr) continue;
            type.cases.emplace_back(found->name, id);
            type.nested = found->parent == declaration.symbol;
        }
    });
    return result;
}

// The tokens of `node` without the whitespace between them.
auto spelling(const expression_text& text, const expression& node) -> std::string {
    auto result = std::string{};
    for (auto index = node.first; index < node.last; ++index) result += text.tokens[index].text;
    return result;
}

class checker final {
public:
    checker(const ir_program& program, const scope_model& scopes,
            const std::unordered_map<symbol_id, sum_type>& sum_types)
        : program_{program}, scopes_{scopes}, sum_types_{sum_types} {}

    struct coverage final {
        // Null when the subject's type is not a sum type.
        const sum_type* type = nullptr;
        // The cases not covered.
        std::string missing;
    };

    // The cases of its subject's sum type that `inspect` at `point`, written
    // at `at`, does not cover.
    auto missing(const expression_text& text, const expression& inspect, scope_point point,
                 source_position at) const -> coverage {
        const auto* type = subject_type(text, inspect.children[0], point, at);
        if (type == nullptr) return {};
        auto covered = std::vector<symbol_id>{};
        for (auto index = std::size_t{2}; index < inspect.children.size(); ++index) {
            const auto parts = inspect_alternative_of(text.tokens, inspect.children[index]);
            if (parts.guard != nullptr) continue;
            for (const auto* pattern : parts.patterns) {
                // A type case as a type, or an enumerator as a value `(E::a)`.
                const auto is_type = pattern->kind == expression_kind::sequence;
                const auto* named = is_type ? pattern
                    : pattern->kind == expression_kind::group && pattern->children.size() == 1 &&
                            pattern->children.front().kind == expression_kind::name
                        ? &pattern->children.front() : nullptr;
                if (named != nullptr) covered.push_back(symbol_of(text, *named, point, is_type));
            }
        }
        // The sum type itself, `is S`, covers every case.
        if (std::find(covered.begin(), covered.end(), type->symbol) != covered.end()) {
            return {type, {}};
        }
        auto result = std::string{};
        for (const auto& [name, symbol] : type->cases) {
            if (std::find(covered.begin(), covered.end(), symbol) == covered.end()) {
                result += (result.empty() ? "" : ", ") +
                    (type->nested ? type->name + "::" : "") + name;
            }
        }
        return {type, result};
    }

private:
    const ir_program& program_;
    const scope_model& scopes_;
    const std::unordered_map<symbol_id, sum_type>& sum_types_;

    // The type (`is_type`), through aliases and a leading `const`, or value a
    // type-id or a name in `node` names at `point`, or `invalid_symbol`. A class
    // template names no one case, since a specialization or the template covers
    // only some values of the case.
    [[nodiscard]] auto symbol_of(const expression_text& text, const expression& node,
                                 scope_point point, bool is_type) const -> symbol_id {
        auto name = std::string{};
        auto index = node.first;
        while (is_type && index < node.last && text.tokens[index].text == "const") ++index;
        for (; index < node.last; ++index) name += text.tokens[index].text;
        const auto* found = scopes_.lookup(name, point);
        if (found == nullptr) return invalid_symbol;
        const auto* resolved = scopes_.resolve(*found);
        if (const auto* aliased = scopes_.aliased(*resolved); is_type && aliased != nullptr) {
            resolved = aliased;
        }
        if (resolved->is_template) return invalid_symbol;
        return (resolved->kind == scope_model::entry_kind::type) == is_type ? resolved->symbol
                                                                            : invalid_symbol;
    }

    // The function expression around `at`, innermost, and its capture `name`
    // (`x$` is `_0` in the body), or nulls.
    [[nodiscard]] auto capture_at(std::string_view name, source_position at) const
        -> std::pair<const ir_declaration*, const function_expression::capture*> {
        const auto key = [](source_position position) {
            return std::pair{position.line, position.column};
        };
        const auto* lambda = static_cast<const ir_declaration*>(nullptr);
        for (const auto& declaration : program_.declarations) {
            if (is_function_expression_name(declaration.name) &&
                key(declaration.span.begin) <= key(at) && key(at) < key(declaration.span.end) &&
                (lambda == nullptr || key(lambda->span.begin) < key(declaration.span.begin))) {
                lambda = &declaration;
            }
        }
        const auto* expression = lambda == nullptr
            ? nullptr : find_function_expression(program_.function_expressions, lambda->name);
        if (expression == nullptr) return {};
        for (const auto& capture : expression->captures) {
            if (capture.name == name) return {lambda, &capture};
        }
        return {};
    }

    // The sum type the declared type of the subject `node` names: a name or a
    // member `this.m`, or the dereference `p*` of one declared as a pointer
    // to one, each possibly parenthesized, or a capture `x$` of one. `this`
    // has the type of the enclosing type.
    [[nodiscard]] auto subject_type(const expression_text& text, const expression& node,
                                    scope_point point, source_position at) const
        -> const sum_type* {
        const auto* subject = &node;
        while (subject->kind == expression_kind::group && subject->children.size() == 1) {
            subject = &subject->children.front();
        }
        const auto dereferenced = subject->kind == expression_kind::postfix &&
            subject->children.size() == 1 && text.tokens[subject->op].text == "*";
        const auto& name = dereferenced ? subject->children.front() : *subject;
        const auto is_this = [&](const expression& value) {
            if (value.kind != expression_kind::name || value.last != value.first + 1 ||
                text.tokens[value.first].text != "this") {
                return false;
            }
            const auto* found = scopes_.lookup("this", point);
            return found != nullptr && found->kind == scope_model::entry_kind::parameter;
        };
        const auto* entry = static_cast<const scope_model::entry*>(nullptr);
        if (name.kind == expression_kind::member && name.children.size() == 2 &&
            is_this(name.children[0]) && name.children[1].kind == expression_kind::name) {
            const auto* type = scopes_.enclosing_type(point);
            entry = type == nullptr ? nullptr
                                    : scopes_.member(*type, spelling(text, name.children[1]));
        }
        else if (name.kind == expression_kind::name &&
                 std::all_of(text.tokens.begin() + name.first, text.tokens.begin() + name.last,
                     [](const auto& token) {
                         return token.kind == expression_token_kind::identifier || token.text == "::";
                     })) {
            if (!dereferenced && is_this(name)) {
                const auto* type = scopes_.enclosing_type(point);
                const auto found = type == nullptr ? sum_types_.end()
                                                   : sum_types_.find(type->symbol);
                return found == sum_types_.end() ? nullptr : &found->second;
            }
            entry = scopes_.lookup(spelling(text, name), point);
            // A capture is a copy of the value it captures, where the
            // function expression is.
            if (entry == nullptr && !dereferenced && name.last == name.first + 1) {
                const auto [lambda, capture] = capture_at(text.tokens[name.first].text, at);
                const auto& captured = capture == nullptr ? text : capture->expression.tree();
                if (capture != nullptr && captured.root.children.size() == 1) {
                    return subject_type(captured, captured.root.children.front(),
                                        scopes_.outside(lambda->symbol), lambda->span.begin);
                }
            }
        }
        if (entry != nullptr) entry = scopes_.resolve(*entry);
        // An object or parameter; a function's type is not its value's.
        using kind = scope_model::entry_kind;
        if (entry == nullptr || entry->type.is_wildcard() ||
            (entry->kind != kind::object && entry->kind != kind::parameter &&
             entry->kind != kind::statement_parameter && entry->kind != kind::template_parameter)) {
            return nullptr;
        }
        // The declared type below its `const`, and for `p*` below its pointer.
        const auto unqualified = [](const type_id* type) {
            while (type->kind == type_kind::constant && !type->children.empty()) {
                type = &type->children.front();
            }
            return type;
        };
        const auto* declared = unqualified(&entry->type);
        if (dereferenced) {
            if (declared->kind != type_kind::pointer || declared->children.empty()) return nullptr;
            declared = unqualified(&declared->children.front());
        }
        if (declared->kind == type_kind::pointer) return nullptr;
        // The type is named where the subject is declared.
        const auto declared_at = entry->scope == scope_point::none
            ? point : scope_point{entry->scope, entry->ordinal};
        const auto* type = scopes_.lookup(declared->text, declared_at);
        // An alias of a type that is not a specialization names that type.
        for (auto depth = 0; type != nullptr && depth < 8; ++depth) {
            type = scopes_.resolve(*type);
            if (type->kind != scope_model::entry_kind::type || type->alias.empty() ||
                type->alias.find('<') != std::string::npos) {
                break;
            }
            type = scopes_.lookup(type->alias, {type->scope, type->ordinal});
        }
        if (type == nullptr) return nullptr;
        const auto found = sum_types_.find(type->symbol);
        return found == sum_types_.end() ? nullptr : &found->second;
    }
};

// The `}` that closes the inspect expression whose `inspect` token is
// `tokens[start]`.
auto inspect_close(const token_list& tokens, std::size_t start) -> std::optional<std::size_t> {
    const auto brace = parser_detail::find_top_level(tokens, start + 1, tokens.size(),
        parser_detail::angle_rule::expression,
        [&](std::size_t at) { return tokens[at].text == "{" || tokens[at].text == ";"; });
    if (brace == tokens.size() || tokens[brace].text != "{") return std::nullopt;
    return detail::bracket_close(tokens, brace, tokens.size());
}

// The inspect expression whose `inspect` token is `tokens[start]`, parsed.
auto parse_inspect(const token_list& tokens, std::size_t start, const experiment_set& experiments)
    -> std::optional<expression_text> {
    const auto close = inspect_close(tokens, start);
    if (!close) return std::nullopt;
    auto parsed = parse_expression_text(parser_detail::spaced_text(tokens, start, *close + 1), experiments.enabled("try-operator"),
                                        experiments.enabled("comprehension"));
    const auto& root = parsed.root;
    if (root.children.size() != 1 || root.children.front().kind != expression_kind::inspect ||
        root.children.front().last != parsed.tokens.size()) {
        return std::nullopt;
    }
    return parsed;
}

}

auto check_inspect_patterns(const ir_program& program, const scope_model& scopes,
                            const token_list& tokens, const experiment_set& experiments,
                            std::vector<diagnostic>& diagnostics) -> void {
    const auto sum_types = sum_types_of(program);
    const auto check = checker{program, scopes, sum_types};
    // The tokens of the program, of each capture, and of their interpolations.
    auto owned = std::deque<token_list>{};
    auto sections = std::vector<const token_list*>{&tokens};
    for (const auto& expression : program.function_expressions) {
        for (const auto& capture : expression.captures) {
            sections.push_back(&owned.emplace_back(parser_detail::source_tokens(capture.expression)));
        }
    }
    for (auto section = std::size_t{0}; section < sections.size(); ++section) {
        for (const auto& value : *sections[section]) {
            if (value.kind != token_kind::string_literal) continue;
            for (auto& part : parser_detail::interpolation_tokens(value)) {
                sections.push_back(&owned.emplace_back(std::move(part)));
            }
        }
    }
    auto inspects = std::unordered_map<std::uint64_t, std::pair<std::size_t, std::size_t>>{};
    const auto key = [](source_position at) {
        return std::uint64_t{at.line} << 32 | at.column;
    };
    for (auto section = std::size_t{0}; section < sections.size(); ++section) {
        for (auto index = std::size_t{0}; index < sections[section]->size(); ++index) {
            if ((*sections[section])[index].text == "inspect") {
                inspects.emplace(key((*sections[section])[index].span.begin),
                                 std::pair{section, index});
            }
        }
    }
    const auto is_wildcard_error = [](const diagnostic& value) {
        return value.code == "invalid-inspect" && value.message == inspect_wildcard_message;
    };
    auto errors = std::vector<std::uint64_t>{};
    for (const auto& value : diagnostics) {
        if (value.severity == diagnostic_severity::error && !is_wildcard_error(value)) {
            errors.push_back(key(value.span.begin));
        }
    }
    std::erase_if(diagnostics, [&](diagnostic& value) {
        if (!is_wildcard_error(value)) return false;
        const auto found = inspects.find(key(value.span.begin));
        if (found == inspects.end()) return false;
        const auto& section = *sections[found->second.first];
        const auto parsed = parse_inspect(section, found->second.second, experiments);
        // An inspect with a syntax error in it may cover its subject.
        if (!parsed) {
            const auto close = inspect_close(section, found->second.second);
            const auto last = close ? key(section[*close].span.begin)
                                    : std::numeric_limits<std::uint64_t>::max();
            return std::any_of(errors.begin(), errors.end(), [&](std::uint64_t at) {
                return key(value.span.begin) < at && at <= last;
            });
        }
        const auto [type, missing] = check.missing(*parsed, parsed->root.children.front(),
                                                   scopes.at(value.span.begin), value.span.begin);
        if (type == nullptr) return false;
        if (missing.empty()) return true;
        value.code = "inspect-not-exhaustive";
        value.message = "inspect of '" + type->name + "' does not cover " + missing +
            " - add alternatives or 'is _'";
        return false;
    });
}

}
