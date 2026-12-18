// The `patterns` experiment: inspects that need no `is _` because their
// alternatives cover every case of their subject's `@adt`, `@enum` or
// `@sealed` type.

#include <cppfrontier/pipeline.hpp>
#include "check/check.hpp"
#include "check/safety_detail.hpp"
#include "check/typed_entities.hpp"
#include "facts.hpp"

#include <algorithm>
#include <limits>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include "brackets.hpp"
#include "cpp1_expression_renderer.hpp"
#include "ir_walk.hpp"
#include "lowering.hpp"
#include "parser_context.hpp"
#include "scope_model.hpp"

namespace cppfrontier {

namespace {

auto is_wildcard_error(const diagnostic& value) -> bool {
    return value.code == "invalid-inspect" && value.message == inspect_wildcard_message;
}

auto position_key(source_position at) -> std::uint64_t {
    return std::uint64_t{at.line} << 32 | at.column;
}

// The `}` that closes the inspect expression whose `inspect` token is
// `tokens[start]`.
auto inspect_close(const token_list& tokens, std::size_t start) -> std::optional<std::size_t> {
    const auto brace = parser_detail::find_top_level(tokens, start + 1, tokens.size(),
        parser_detail::angle_rule::expression,
        [&](std::size_t at) { return tokens[at].text == "{" || tokens[at].text == ";"; });
    if (brace == tokens.size() || tokens[brace].text != "{") return std::nullopt;
    return detail::bracket_close(tokens, brace, tokens.size());
}

// Whether no alternative of `inspect` matches every value.
auto lacks_wildcard(const expression_text& text, const expression& inspect) -> bool {
    for (auto index = std::size_t{2}; index < inspect.children.size(); ++index) {
        if (inspect_alternative_of(text.tokens, inspect.children[index]).matches_anything()) {
            return false;
        }
    }
    return true;
}

// An inspect without a wildcard alternative, in a text that knows where it is
// written, with the declaration whose code it is.
struct located_inspect final {
    const ir_declaration* declaration = nullptr;
    // What keeps `text` alive: a copy of a text made for the visit, as an
    // expression body's, or an interpolation's text.
    std::shared_ptr<const void> owner;
    const expression_text* text = nullptr;
    const expression* node = nullptr;
    source_position at;
};

// Each such inspect of the program's statements, bodies, initializers,
// contracts, default arguments and captures, and of their string
// interpolations.
auto located_inspects(const ir_program& program, const scope_model& scopes)
    -> std::vector<located_inspect> {
    auto result = std::vector<located_inspect>{};
    const auto visit_text = [&](const auto& self, const ir_declaration& declaration,
                                const std::shared_ptr<const void>& owner, const expression_text& tree) -> void {
        const auto visit = [&](const auto& visit_node, const expression& node) -> void {
            if (node.kind == expression_kind::inspect && node.children.size() >= 2 && lacks_wildcard(tree, node)) {
                if (const auto found = expression_node(tree, node)) {
                    result.push_back({&declaration, owner, &tree, &node, found->span.begin});
                }
            }
            for (const auto& child : node.children) visit_node(visit_node, child);
        };
        visit(visit, tree.root);
        for (auto index = std::size_t{0}; index < tree.tokens.size(); ++index) {
            if (tree.tokens[index].kind != expression_token_kind::string ||
                tree.tokens[index].text.find(")$") == std::string::npos) {
                continue;
            }
            const auto nested = std::make_shared<const std::vector<expression_text>>(interpolated_texts(tree, index));
            for (const auto& each : *nested) self(self, declaration, nested, each);
        }
    };
    const auto visit_parsed = [&](const ir_declaration& declaration, const parsed_expression& text) {
        if (text.source().find("inspect") == std::string::npos) return;
        const auto owned = std::make_shared<const parsed_expression>(text);
        visit_text(visit_text, declaration, owned, owned->tree());
    };
    auto checked = std::set<const function_body*>{};
    ir_detail::visit_declarations(program.declarations, [&](const ir_declaration& declaration) {
        safety_detail::visit_declaration_texts(declaration, scopes,
            [&](const parsed_expression& text, source_span, scope_point) { visit_parsed(declaration, text); },
            checked);
        // A capture is evaluated where its function expression is.
        if (const auto* expression = find_function_expression(program.function_expressions, declaration.name)) {
            for (const auto& capture : expression->captures) visit_parsed(declaration, capture.expression);
        }
    });
    return result;
}

// A type with `sum_cases`, with the name and declaration of each case.
struct sum_type final {
    std::vector<std::pair<std::string, const ir_declaration*>> cases;
    // The cases are its members (`@adt`, `@enum`), not types of their own (`@sealed`).
    bool nested = true;
};

// The sum types by their declarations' nodes.
class sum_types final {
public:
    explicit sum_types(const ir_program& program) {
        auto declarations = std::unordered_map<symbol_id, const ir_declaration*>{};
        const auto index = [&](const ir_declaration& declaration) {
            declarations.emplace(declaration.symbol, &declaration);
        };
        ir_detail::visit_declarations(program.declarations, index);
        ir_detail::visit_declarations(program.included, index);
        for (const auto& [symbol, declaration] : declarations) {
            const auto node = declaration->sum_cases.empty() ? std::nullopt : declaration_node(*declaration);
            if (!node) continue;
            auto& type = types_[*node];
            for (const auto id : declaration->sum_cases) {
                const auto* found = find_symbol(program, id);
                if (found == nullptr) continue;
                const auto case_declaration = declarations.find(id);
                type.cases.emplace_back(found->name, case_declaration == declarations.end()
                                                         ? nullptr : case_declaration->second);
                type.nested = found->parent == symbol;
            }
        }
    }

    [[nodiscard]] auto find(const std::optional<cpp2_ref>& node) const -> const sum_type* {
        if (!node) return nullptr;
        const auto found = types_.find(*node);
        return found == types_.end() ? nullptr : &found->second;
    }

private:
    std::map<cpp2_ref, sum_type> types_;
};

// The last component of a qualified name, `none` of `Opt<int>::none`.
auto simple_name(std::string_view qualified) -> std::string_view {
    const auto at = qualified.rfind("::");
    return at == std::string_view::npos ? qualified : qualified.substr(at + 2);
}

// The diagnostic `code` at the `inspect` keyword.
auto inspect_error(source_position at, std::string code, std::string message) -> diagnostic {
    return {std::move(code), diagnostic_severity::error, {at, {at.line, at.column + 7}}, std::move(message)};
}

// Checks each inspect without a wildcard alternative in each context its code
// is bound in: its subject's type must be a sum type whose every case an
// unguarded alternative names.
class exhaustiveness_checker final {
public:
    explicit exhaustiveness_checker(const check_input& input)
        : input_{input}, facts_{*input.types}, entities_{input.program} {}

    auto check(const std::vector<located_inspect>& inspects) -> std::vector<diagnostic> {
        auto by_entity = std::map<cpp2_ref, std::vector<const located_inspect*>>{};
        auto result = std::vector<diagnostic>{};
        for (const auto& inspect : inspects) {
            if (const auto entity = entities_.entity_of(*inspect.declaration)) by_entity[*entity].push_back(&inspect);
            else result.push_back(wildcard_error(inspect));
        }
        for (const auto& [entity, list] : by_entity) {
            auto decided = std::set<const located_inspect*>{};
            const auto run = [&](context_id context) {
                auto found = std::vector<diagnostic>{};
                for (const auto* inspect : list) {
                    if (check_in(*inspect, context, found)) decided.insert(inspect);
                }
                return found;
            };
            const auto found = for_each_instantiation(facts_, entity, run);
            result.insert(result.end(), found.begin(), found.end());
            // Code in a template that is never instantiated is not checked;
            // other code needs `is _` where Clang's facts say nothing.
            for (const auto* inspect : list) {
                if (!decided.contains(inspect) && !entities_.templated(*inspect->declaration)) {
                    result.push_back(wildcard_error(*inspect));
                }
            }
        }
        return result;
    }

private:
    const check_input& input_;
    const facts& facts_;
    typed_entities entities_;
    // The sum types of each file of the unit read.
    mutable std::map<const ir_program*, sum_types> sums_;

    [[nodiscard]] auto sums_of(const ir_program& program) const -> const sum_types& {
        return sums_.try_emplace(&program, program).first->second;
    }

    static auto wildcard_error(const located_inspect& inspect) -> diagnostic {
        return inspect_error(inspect.at, "invalid-inspect", std::string{inspect_wildcard_message});
    }

    // The type of the subject `node` in `context`: a name, a member `this.m`,
    // a dereference `p*` or any other expression, possibly parenthesized.
    [[nodiscard]] auto subject_type(const expression_text& text, const expression& node,
                                    context_id context) const -> std::optional<type_ref> {
        const auto* subject = &node;
        while (subject->kind == expression_kind::group && subject->children.size() == 1) {
            subject = &subject->children.front();
        }
        // A dereference `p*` of a class is bound on its operator.
        const auto overloaded = subject->kind == expression_kind::postfix && subject->children.size() == 1 &&
            text.tokens[subject->op].text == "*";
        const auto at = overloaded ? expression_node(text, subject->op, subject->op + 1, node_kind::operator_)
                                   : std::nullopt;
        auto result = at ? facts_.type_of(*at, context) : std::nullopt;
        if (const auto whole = expression_node(text, *subject); !result && whole) {
            result = facts_.type_of(*whole, context);
            // A capture `x$` is bound as one.
            if (!result) result = facts_.type_of({whole->file, whole->span, node_kind::capture}, context);
        }
        // A member's binding is on its name.
        if (!result && subject->kind == expression_kind::member && subject->children.size() == 2) {
            const auto name = expression_node(text, subject->children[1]);
            result = name ? facts_.type_of(*name, context) : std::nullopt;
        }
        return result;
    }

    // The declaration a pattern names in `context`: the class of a type `T`,
    // or the value `(E::a)`; none where it is dependent.
    [[nodiscard]] auto pattern_declaration(const expression_text& text, const expression& pattern,
                                           context_id context) const -> std::optional<decl_ref> {
        if (pattern.kind == expression_kind::sequence) {
            const auto node = expression_node(text, pattern.first, pattern.last, node_kind::type);
            const auto type = node ? facts_.type_of(*node, context) : std::nullopt;
            return type ? facts_.type(*type).declaration : std::nullopt;
        }
        const auto node = expression_node(text, pattern.children.front());
        return node && facts_.type_of(*node, context) ? facts_.declaration(*node, context) : std::nullopt;
    }

    // Checks `inspect` in `context`, adding its diagnostic to `found`; false
    // when the context does not know the subject's type or what a pattern names.
    auto check_in(const located_inspect& inspect, context_id context, std::vector<diagnostic>& found) const
        -> bool {
        const auto& text = *inspect.text;
        const auto& node = *inspect.node;
        const auto type = subject_type(text, node.children[0], context);
        if (!type) return false;
        const auto& info = facts_.type(*type);
        // The subject's type is a sum type of any file of the unit, its cases
        // declared in that file.
        const auto declared = info.declaration ? unit_declaration_of(input_, *info.declaration) : std::nullopt;
        const auto* sums = declared ? &sums_of(declared->program) : nullptr;
        const auto* sum = sums != nullptr ? sums->find(declared->node) : nullptr;
        if (sum == nullptr) {
            found.push_back(wildcard_error(inspect));
            return true;
        }
        auto named = std::vector<decl_ref>{};
        for (auto index = std::size_t{2}; index < node.children.size(); ++index) {
            const auto parts = inspect_alternative_of(text.tokens, node.children[index]);
            if (parts.guard != nullptr) continue;
            for (const auto* pattern : parts.patterns) {
                const auto is_type = pattern->kind == expression_kind::sequence;
                const auto is_value = pattern->kind == expression_kind::group && pattern->children.size() == 1 &&
                    pattern->children.front().kind == expression_kind::name;
                if (!is_type && !is_value) continue;
                const auto declaration = pattern_declaration(text, *pattern, context);
                if (!declaration) return false;
                named.push_back(*declaration);
            }
        }
        const auto subject = *info.declaration;
        // The sum type itself, `is S`, covers every case.
        if (std::ranges::find(named, subject) != named.end()) return true;
        // A member case is named as a member of the subject's own type, so
        // `Opt<int>::none` is no case of an `Opt<double>`; a case that is a
        // type of its own is named by its declaration, and when it is a sum
        // type itself, also by naming each of its cases. A case that is a
        // class template is never named, as `is Scaled<int>` matches one
        // specialization.
        const auto covers = [&](const auto& self, const sum_type& type, const std::string& name,
                                const ir_declaration* declaration) -> bool {
            if (declaration != nullptr && !declaration->template_parameters.empty()) return false;
            const auto own = declaration != nullptr ? declaration_node(*declaration) : std::nullopt;
            const auto is_named = std::ranges::any_of(named, [&](decl_ref value) {
                const auto& known = facts_.decl(value);
                if (type.nested) return known.parent == subject && simple_name(known.qualified_name) == name;
                const auto case_declaration = own ? unit_declaration_of(input_, value) : std::nullopt;
                return case_declaration && &case_declaration->program == &declared->program &&
                    case_declaration->node == *own;
            });
            if (is_named) return true;
            const auto* nested = type.nested ? nullptr : sums->find(own);
            return nested != nullptr && !nested->cases.empty() &&
                std::ranges::all_of(nested->cases, [&](const auto& each) {
                    return self(self, *nested, each.first, each.second);
                });
        };
        auto spelled = info.cpp2;
        if (spelled.starts_with("const ")) spelled.erase(0, 6);
        auto missing = std::string{};
        for (const auto& [name, declaration] : sum->cases) {
            if (!covers(covers, *sum, name, declaration)) {
                missing += (missing.empty() ? "" : ", ") + (sum->nested ? spelled + "::" : "") + name;
            }
        }
        if (!missing.empty()) {
            found.push_back(inspect_error(inspect.at, "inspect-not-exhaustive",
                "inspect of '" + spelled + "' does not cover " + missing + " - add alternatives or 'is _'"));
        }
        return true;
    }
};

}

auto check_inspect_patterns(const check_input& input, std::vector<diagnostic>& diagnostics)
    -> void {
    const auto& tokens = input.tokens;
    // The inspects whose coverage the typed check decides.
    auto deferred = std::set<std::uint64_t>{};
    for (const auto& inspect : located_inspects(input.program, input.scopes)) {
        deferred.insert(position_key(inspect.at));
    }
    auto starts = std::unordered_map<std::uint64_t, std::size_t>{};
    for (auto index = std::size_t{0}; index < tokens.size(); ++index) {
        if (tokens[index].text == "inspect") starts.emplace(position_key(tokens[index].span.begin), index);
    }
    auto errors = std::vector<std::uint64_t>{};
    for (const auto& value : diagnostics) {
        if (value.severity == diagnostic_severity::error && !is_wildcard_error(value)) {
            errors.push_back(position_key(value.span.begin));
        }
    }
    std::erase_if(diagnostics, [&](const diagnostic& value) {
        if (!is_wildcard_error(value)) return false;
        const auto at = position_key(value.span.begin);
        if (deferred.contains(at)) return true;
        // An inspect with a syntax error in it may cover its subject.
        const auto start = starts.find(at);
        if (start == starts.end()) return false;
        const auto close = inspect_close(tokens, start->second);
        const auto last = close ? position_key(tokens[*close].span.begin)
                                : std::numeric_limits<std::uint64_t>::max();
        return std::any_of(errors.begin(), errors.end(),
                           [&](std::uint64_t error) { return at < error && error <= last; });
    });
}

auto check_inspect_exhaustiveness(const check_input& input, std::vector<diagnostic>& diagnostics)
    -> void {
    // Without Clang, as with `-translate-only`, there are no facts to check with.
    if (input.types == nullptr) return;
    const auto found = exhaustiveness_checker{input}.check(located_inspects(input.program, input.scopes));
    diagnostics.insert(diagnostics.end(), found.begin(), found.end());
}

}
