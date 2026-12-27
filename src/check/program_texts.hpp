#pragma once

#include "../flow/cfg.hpp"
#include "../ir_walk.hpp"
#include "../mentions.hpp"
#include "../scope_model.hpp"

#include <set>
#include <type_traits>
#include <variant>

namespace cppfrontier::safety_detail {

using flow::interpolated_span;
using flow::token_span;

// Calls `visit(text, span, point)` with each expression text of
// `declaration`, not of its members: statements, contracts, default
// arguments, a `requires` clause, an alias's value and an expression body
// (a concept's value too), with the statement or declaration that holds it and the scope point it is
// evaluated at. A body in `checked` is not visited, and is added to it. A
// `visit(text, span, point, discarded)` is also told whether the value of the
// text is discarded, as that of a statement of its own is.
template<class Visit>
auto visit_declaration_texts(const ir_declaration& declaration, const scope_model& scopes,
                             const Visit& visit, std::set<const function_body*>& checked)
    -> void {
    auto point = scope_point{};
    const auto check = [&](const parsed_expression& text, source_span span, bool discarded = false) {
        if constexpr (std::is_invocable_v<Visit, const parsed_expression&, source_span, scope_point, bool>) {
            visit(text, span, point, discarded);
        }
        else {
            visit(text, span, point);
        }
    };
    const auto check_contract = [&](const contract_clause& clause, source_span span) {
        for (const auto& flag : clause.flags) check(flag, span);
        check(clause.group_expression(), span);
        check(clause.condition, span);
        check(clause.message, span);
    };
    const auto check_statement = [&](const statement& value) {
        point = scopes.at(value);
        std::visit([&](const auto& form) {
            using form_type = std::remove_cvref_t<decltype(form)>;
            if constexpr (std::is_same_v<form_type, statement::block_form>) {
                for (const auto& parameter : form.parameters) {
                    point = scopes.at(parameter);
                    check(parameter.initializer, value.span);
                }
            }
            else if constexpr (std::is_same_v<form_type, statement::expression_form>) {
                check(form.text, value.span, value.kind == statement_kind::expression ||
                                                value.kind == statement_kind::discard_statement);
            }
            else if constexpr (std::is_same_v<form_type, statement::declaration_form>) {
                // The initializer knows where it begins, unlike the statement's text.
                const auto initialized = form.declaration && !form.declaration->initializer.empty();
                check(initialized ? form.declaration->initializer : form.text, value.span);
            }
            else if constexpr (std::is_same_v<form_type, statement::destructuring_form>) {
                check(form.initializer, value.span);
            }
            else if constexpr (std::is_same_v<form_type, statement::if_form>) {
                check(form.condition, value.span);
            }
            else if constexpr (std::is_same_v<form_type, statement::loop_form>) {
                check(form.condition, value.span);
                check(form.next, value.span, true);
            }
            else if constexpr (std::is_same_v<form_type, statement::contract_form>) {
                check_contract(form, value.span);
            }
        }, value.form);
    };
    if (!declaration.is_generated) {
        for (const auto& contract : declaration.contracts) {
            point = scopes.inside(declaration.symbol);
            check_contract(contract, declaration.span);
        }
        point = scopes.inside(declaration.symbol);
        for (const auto& parameter : declaration.parameters) {
            check(parameter.default_value, parameter.name_span);
        }
        for (const auto& parameter : declaration.template_parameters) {
            check(parameter.default_value, declaration.span);
        }
        check(declaration.requires_clause, declaration.span);
        if (declaration.kind == declaration_kind::object && !declaration.alias.empty()) {
            check(declaration.alias, declaration.span);
        }
    }
    if (declaration.function_statements) {
        if (checked.insert(declaration.function_statements.get()).second) {
            ir_detail::visit_statements(declaration.function_statements->statements,
                                        check_statement);
        }
    }
    else if (!declaration.is_generated && !declaration.body.empty() &&
             (declaration.kind == declaration_kind::object ||
              declaration.kind == declaration_kind::function ||
              declaration.kind == declaration_kind::concept_declaration)) {
        point = scopes.inside(declaration.symbol);
        const auto text = expression_body_text(declaration.body);
        check(text, declaration.span, declaration.kind == declaration_kind::function &&
                  (has_void_return(declaration) || declaration.name == "operator=" || text.source().size() != declaration.body.source().size()));
    }
}

// Calls `visit(text, span, point)` with each expression text of `program`, as
// `visit_declaration_texts` does.
template<class Visit>
auto visit_texts(const ir_program& program, const scope_model& scopes, const Visit& visit)
    -> void {
    // A generated member may share its source member's body, which is visited once.
    auto checked = std::set<const function_body*>{};
    ir_detail::visit_declarations(program.declarations, [&](const ir_declaration& declaration) {
        visit_declaration_texts(declaration, scopes, visit, checked);
    });
}

// The span of `value`, a mention in `text`: a capture's in the capture, and
// one in an interpolation in it.
inline auto mention_span(const parsed_expression& text, const mention& value, source_span fallback)
    -> source_span {
    if (value.capture != nullptr) return token_span(value.capture->expression, value.token, fallback);
    return interpolated_span(text, value.path)
        .value_or(token_span(text, value.path.front(), fallback));
}

}  // namespace cppfrontier::safety_detail
