#include "function_expression_index.hpp"

#include <algorithm>
#include <iterator>
#include <ranges>
#include <utility>

#include "ir_walk.hpp"
#include "parser_context.hpp"

namespace cppfrontier {

function_expression_index::function_expression_index(const ir_program& input,
                                                     const scope_model& scopes,
                                                     const name_table& names,
                                                     const std::vector<const token*>& source_tokens)
    : input_{input}, scopes_{scopes}, names_{names}, source_tokens_{source_tokens} {
    const auto at = [](source_position value) { return std::pair{value.line, value.column}; };
    for (const auto& declaration : input.declarations) {
        if (is_function_expression_name(declaration.name)) lambdas_.push_back(&declaration);
    }
    const auto encloses = [&](const ir_declaration& outer, const ir_declaration& inner) {
        return &outer != &inner && at(outer.span.begin) <= at(inner.span.begin) &&
            at(inner.span.end) <= at(outer.span.end);
    };
    auto functions = std::vector<const ir_declaration*>{lambdas_};
    const auto collect_functions = [&](const auto& self, const ir_declaration& declaration) -> void {
        if (declaration.kind == declaration_kind::function && !declaration.is_generated) {
            functions.push_back(&declaration);
        }
        for (const auto& member : declaration.members) self(self, member);
    };
    for (const auto& declaration : ir_detail::emitted_declarations{input}) {
        collect_functions(collect_functions, declaration);
    }
    // Spans nest, so a sweep in source order keeps on `open` the functions
    // whose spans may enclose the next one, innermost last.
    std::ranges::stable_sort(functions, [&](const auto* left, const auto* right) {
        return at(left->span.begin) != at(right->span.begin)
            ? at(left->span.begin) < at(right->span.begin)
            : at(right->span.end) < at(left->span.end);
    });
    auto open = std::vector<const ir_declaration*>{};
    for (const auto* candidate : functions) {
        while (!open.empty() && at(open.back()->span.end) < at(candidate->span.begin)) {
            open.pop_back();
        }
        if (is_function_expression_name(candidate->name)) {
            const auto outer = std::find_if(open.rbegin(), open.rend(),
                [&](const auto* value) { return encloses(*value, *candidate); });
            innermost_enclosing_.emplace(candidate, outer == open.rend() ? nullptr : *outer);
        }
        open.push_back(candidate);
    }
    for (const auto* lambda : lambdas_) lambdas_named_.emplace(lambda->name, lambda);
    for (const auto& expression : input.function_expressions) {
        const auto declaration = lambdas_named_.find(expression.name);
        if (expression.captures.empty() && declaration != lambdas_named_.end() &&
            !captures_this(*declaration->second)) {
            capture_free_.insert(expression.name);
        }
    }
    unsafe_blocks_ = ir_detail::unsafe_spans(ir_detail::emitted_declarations{input});
}

auto function_expression_index::named(std::string_view name) const -> const ir_declaration* {
    const auto found = lambdas_named_.find(name);
    return found == lambdas_named_.end() ? nullptr : found->second;
}

auto function_expression_index::enclosing_function(const ir_declaration& lambda) const
    -> const ir_declaration* {
    const auto found = innermost_enclosing_.find(&lambda);
    return found == innermost_enclosing_.end() ? nullptr : found->second;
}

auto function_expression_index::in_default_argument(const ir_declaration& lambda) const -> bool {
    const auto* innermost = enclosing_function(lambda);
    return innermost != nullptr && std::ranges::any_of(
        innermost->parameters, [&](const parameter& value) {
            return std::ranges::any_of(value.default_value.tree().tokens,
                [&](const auto& token) { return token.text == lambda.name; });
        });
}

auto function_expression_index::outside_function_bodies(const ir_declaration& lambda) const -> bool {
    const auto* inner = &lambda;
    const auto* innermost = enclosing_function(lambda);
    while (innermost != nullptr && !in_default_argument(*inner) &&
           is_function_expression_name(innermost->name)) {
        inner = innermost;
        innermost = enclosing_function(*inner);
    }
    return innermost == nullptr || in_default_argument(*inner);
}

auto function_expression_index::in_member_with_this(const ir_declaration& lambda) const -> bool {
    const auto* inner = &lambda;
    const auto* innermost = enclosing_function(lambda);
    while (innermost != nullptr && !in_default_argument(*inner) &&
           is_function_expression_name(innermost->name)) {
        inner = innermost;
        innermost = enclosing_function(*inner);
    }
    return innermost != nullptr && !in_default_argument(*inner) &&
        innermost->scope == declaration_scope::type_scope && receiver(*innermost) != nullptr;
}

auto function_expression_index::bases_known(const scope_model::entry& type) const -> bool {
    auto pending = std::vector<const scope_model::entry*>{&type};
    for (auto index = std::size_t{0}; index < pending.size(); ++index) {
        for (const auto& base : pending[index]->bases) {
            auto name = std::string{base.is_global ? "::" : ""};
            for (const auto& component : base.components) {
                name += (name.empty() || name == "::" ? "" : "::") + component.identifier;
            }
            const auto* found = name.empty() ? nullptr
                : scopes_.lookup(name, {pending[index]->scope, pending[index]->ordinal});
            if (found != nullptr) found = scopes_.resolve(*found);
            if (found == nullptr || found->kind != scope_model::entry_kind::type) return false;
            if (std::ranges::find(pending, found) == pending.end()) pending.push_back(found);
        }
    }
    return true;
}

auto function_expression_index::captures_this(const ir_declaration& lambda) const -> bool {
    const auto at = [](source_position value) { return std::pair{value.line, value.column}; };
    if (!in_member_with_this(lambda)) return false;
    if (lambda.is_generated) return true;
    const auto* type = scopes_.enclosing_type(scopes_.inside(lambda.symbol));
    if (type == nullptr) return true;
    const auto known = bases_known(*type);
    const auto names_member = [&](const scope_model::entry* found) {
        if (found == nullptr) return !known;
        const auto* owner = scopes_.enclosing_type(found->point());
        if (owner == nullptr || !scopes_.declared_in(*found, *owner)) return false;
        return found->kind == scope_model::entry_kind::function
            ? scopes_.overload_has_this(*found)
            : found->kind == scope_model::entry_kind::object && !found->is_static_or_alias;
    };
    // Whether the name `bound` is written as needs `this`; a capture names
    // the function expression's own copy.
    const auto bound_needs_this = [&](const name_resolution& bound, bool called) {
        if (bound.use == name_use::capture) return false;
        const auto member = bound.use == name_use::member || bound.use == name_use::ufcs ||
            bound.use == name_use::maybe_ufcs;
        if (!member) return names_member(bound.target);
        // The fallback `f(x, args)` of a UFCS call needs `this` when `f`
        // names a member function, unless the call names the free
        // function the member hides, or Cpp1 lookup skips a dependent base.
        if (!called || bound.call.kind == cppfrontier::call_kind::none ||
            bound.call.kind == cppfrontier::call_kind::member || bound.call.hidden != nullptr ||
            scopes_.in_dependent_base(bound.name, scopes_.at(bound.span.begin))) {
            return false;
        }
        return names_member(bound.call.function);
    };
    const auto needs_this = [&](const token& value, bool called) {
        if (value.text == "this") return true;
        if (value.kind != token_kind::identifier) return false;
        if (const auto* nested = value.text != lambda.name
                ? find_function_expression(input_.function_expressions, value.text) : nullptr) {
            for (const auto& capture : nested->captures) {
                const auto& tree = capture.expression.tree();
                for (auto index = std::size_t{0}; index < tree.tokens.size(); ++index) {
                    if (tree.tokens[index].text == "this") return true;
                    if (tree.tokens[index].kind != expression_token_kind::identifier) continue;
                    const auto next = index + 1 < tree.tokens.size()
                        ? std::string_view{tree.tokens[index + 1].text} : std::string_view{};
                    if (const auto* bound = names_.at(tree, index);
                        bound != nullptr && bound_needs_this(*bound, next == "(" || next == "<")) {
                        return true;
                    }
                }
            }
            return false;
        }
        const auto* bound = names_.at(value.span.begin);
        return bound != nullptr && bound->name == value.text && bound_needs_this(*bound, called);
    };
    auto pending = std::vector<token>{};
    const auto reads_this = [&](auto begin, auto end, auto token_of) {
        for (auto current = begin; current != end; ++current) {
            const auto& value = token_of(current);
            const auto next = std::next(current);
            const auto called = next != end &&
                (token_of(next).text == "(" || token_of(next).text == "<");
            // An unevaluated operand needs no capture.
            if (called && token_of(next).text == "(" &&
                (value.text == "decltype" || value.text == "type_of" ||
                 value.text == "sizeof" || value.text == "alignof" ||
                 value.text == "noexcept")) {
                current = next;
                for (auto depth = 0; current != end; ++current) {
                    const auto& text = token_of(current).text;
                    depth += text == "(" ? 1 : text == ")" ? -1 : 0;
                    if (depth == 0) break;
                }
                if (current == end) break;
                continue;
            }
            if (needs_this(value, called)) return true;
            if (value.kind == token_kind::string_literal) pending.push_back(value);
        }
        return false;
    };
    const auto first = std::lower_bound(source_tokens_.begin(), source_tokens_.end(),
        at(lambda.span.begin), [&](const token* value, const auto& position) {
            return at(value->span.begin) < position;
        });
    const auto last = std::upper_bound(first, source_tokens_.end(),
        at(lambda.span.end), [&](const auto& position, const token* value) {
            return position < at(value->span.begin);
        });
    if (reads_this(first, last, [](auto current) -> const token& { return **current; })) {
        return true;
    }
    for (auto index = std::size_t{0}; index < pending.size(); ++index) {
        for (auto& part : parser_detail::interpolation_tokens(pending[index])) {
            if (reads_this(part.begin(), part.end(),
                     [](auto current) -> const token& { return *current; })) {
                return true;
            }
        }
    }
    return false;
}

auto function_expression_index::find(std::string_view name) const -> std::optional<place> {
    if (!is_function_expression_name(name)) return std::nullopt;
    const auto* lambda = named(name);
    const auto* expression = find_function_expression(input_.function_expressions, name);
    if (lambda == nullptr || expression == nullptr) return std::nullopt;
    const auto* enclosing = enclosing_function(*lambda);
    return place{.lambda = lambda, .expression = expression, .enclosing = enclosing,
                 .is_unsafe = ir_detail::inside_any(unsafe_blocks_, lambda->span),
                 .is_nonlocal = enclosing == nullptr || in_default_argument(*lambda),
                 .captures_this = captures_this(*lambda)};
}

}
