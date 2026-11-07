#include <cppfrontier/pipeline.hpp>

#include <algorithm>
#include <deque>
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
    checker(const scope_model& scopes, const std::unordered_map<symbol_id, sum_type>& sum_types)
        : scopes_{scopes}, sum_types_{sum_types} {}

    struct coverage final {
        // Null when the subject's type is not a sum type.
        const sum_type* type = nullptr;
        // The cases not covered.
        std::string missing;
        // An alternative names a case as a type-id, `is E::a`, which tests a type.
        std::string as_type;
    };

    // The cases of its subject's sum type that `inspect` at `point` does not cover.
    auto missing(const expression_text& text, const expression& inspect, scope_point point) const
        -> coverage {
        const auto* type = subject_type(text, inspect.children[0], point);
        if (type == nullptr) return {};
        auto covered = std::vector<symbol_id>{};
        auto as_type = std::string{};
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
                if (is_type && as_type.empty() && is_case(*type,
                        symbol_of(text, *pattern, point, false))) {
                    as_type = spelling(text, *pattern);
                }
            }
        }
        auto result = std::string{};
        for (const auto& [name, symbol] : type->cases) {
            if (std::find(covered.begin(), covered.end(), symbol) == covered.end()) {
                result += (result.empty() ? "" : ", ") +
                    (type->nested ? type->name + "::" : "") + name;
            }
        }
        return {type, result, as_type};
    }

private:
    const scope_model& scopes_;
    const std::unordered_map<symbol_id, sum_type>& sum_types_;

    [[nodiscard]] static auto is_case(const sum_type& type, symbol_id symbol) -> bool {
        return symbol != invalid_symbol && std::any_of(type.cases.begin(), type.cases.end(),
            [&](const auto& value) { return value.second == symbol; });
    }

    // The type (`is_type`) or value a type-id or a name in `node` names at
    // `point`, or `invalid_symbol`.
    [[nodiscard]] auto symbol_of(const expression_text& text, const expression& node,
                                 scope_point point, bool is_type) const -> symbol_id {
        const auto* found = scopes_.lookup(spelling(text, node), point);
        if (found == nullptr) return invalid_symbol;
        const auto* resolved = scopes_.resolve(*found);
        return (resolved->kind == scope_model::entry_kind::type) == is_type ? resolved->symbol
                                                                            : invalid_symbol;
    }

    // The sum type the declared type of the subject `node` names: a name or a
    // member `this.m`, or the dereference `p*` of one declared as a pointer
    // to one, each possibly parenthesized. `this` has the type of the
    // enclosing type.
    [[nodiscard]] auto subject_type(const expression_text& text, const expression& node,
                                    scope_point point) const -> const sum_type* {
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
        else if (name.kind == expression_kind::name && name.last == name.first + 1) {
            if (!dereferenced && is_this(name)) {
                const auto* type = scopes_.enclosing_type(point);
                const auto found = type == nullptr ? sum_types_.end()
                                                   : sum_types_.find(type->symbol);
                return found == sum_types_.end() ? nullptr : &found->second;
            }
            entry = scopes_.lookup(spelling(text, name), point);
        }
        if (entry == nullptr || entry->kind == scope_model::entry_kind::type ||
            entry->type.is_wildcard()) {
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
        const auto& type_text = declared->text;
        const auto* type = scopes_.lookup(type_text, point);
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

// The inspect expression whose `inspect` token is `tokens[start]`, parsed.
auto parse_inspect(const token_list& tokens, std::size_t start, const experiment_set& experiments)
    -> std::optional<expression_text> {
    const auto brace = parser_detail::find_top_level(tokens, start + 1, tokens.size(),
        parser_detail::angle_rule::expression,
        [&](std::size_t at) { return tokens[at].text == "{" || tokens[at].text == ";"; });
    if (brace == tokens.size() || tokens[brace].text != "{") return std::nullopt;
    const auto close = detail::bracket_close(tokens, brace, tokens.size());
    if (!close) return std::nullopt;
    auto source = std::string{};
    for (auto index = start; index <= *close; ++index) {
        source += (source.empty() ? "" : " ") + tokens[index].text;
    }
    auto parsed = parse_expression_text(source, experiments.enabled("try-operator"),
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
    const auto check = checker{scopes, sum_types};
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
    std::erase_if(diagnostics, [&](diagnostic& value) {
        if (value.code != "invalid-inspect" || value.message != inspect_wildcard_message) {
            return false;
        }
        const auto found = inspects.find(key(value.span.begin));
        if (found == inspects.end()) return false;
        const auto parsed = parse_inspect(*sections[found->second.first], found->second.second,
                                          experiments);
        if (!parsed) return false;
        const auto [type, missing, as_type] = check.missing(
            *parsed, parsed->root.children.front(), scopes.at(value.span.begin));
        if (type == nullptr) return false;
        if (missing.empty()) return true;
        value.code = "inspect-not-exhaustive";
        value.message = "inspect of '" + type->name + "' does not cover " + missing +
            " - add alternatives or 'is _'" + (as_type.empty() ? "" :
                "; 'is " + as_type + "' tests a type, so write 'is (" + as_type +
                ")' to match the value");
        return false;
    });
}

}
