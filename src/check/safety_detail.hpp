#pragma once

// Internal to the safety analyses: src/safety.cpp (`analyze_safety`, the flow
// analyses and the plan) and the checks it runs from src/check/: dangling.cpp,
// holder_sites.cpp, pointer_checks.cpp, comparisons.cpp and language_rules.cpp.

#include <cppfrontier/expression.hpp>
#include <cppfrontier/pipeline.hpp>

#include "../cpp1_text.hpp"
#include "../declaration_bindings.hpp"

#include <algorithm>
#include <cctype>
#include <array>
#include <charconv>
#include <cmath>
#include <cstdlib>
#include <deque>
#include <functional>
#include <limits>
#include <map>
#include <optional>
#include <memory>
#include <set>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

#include "../brackets.hpp"
#include "../cpp1_expression_renderer.hpp"
#include "../ir_walk.hpp"
#include "../capture_changes.hpp"
#include "check.hpp"
#include "../flow/definite_init.hpp"
#include "../flow/last_use.hpp"
#include "../no_return.hpp"
#include "../known_types.hpp"
#include "../member_calls.hpp"
#include "../mentions.hpp"
#include "../parser_context.hpp"
#include "../scope_model.hpp"

namespace cppfrontier::safety_detail {

using flow::local_use;
using flow::local_uses;
using flow::token_span;
using flow::interpolated_span;
using flow::held_uses;
using flow::reachable_list;
using flow::referent;
using flow::site_list;
using flow::use_site;
using scope_entry = scope_model::entry;

// The functions of the program, to find how a call passes an argument.
class known_callees final {
public:
    explicit known_callees(const known_types& types) : types_{types} {}

    [[nodiscard]] auto types() const -> const known_types& { return types_; }

    // The candidates of the call that `value` is a whole argument or the callee of.
    [[nodiscard]] auto candidates(const mention& value, scope_point point) const
        -> call_candidates {
        const auto* call = value.callee_of != nullptr ? value.callee_of : value.call;
        return call == nullptr ? call_candidates{} : types_.callees(*value.text, *call, point);
    }

    // Whether the call that `value` is a whole argument of passes it by
    // `copy`, `move` or `forward`: every candidate of the call, and at least
    // one, has such a parameter there, a parameter pack for `xs...`, and no
    // Cpp1 line may declare another overload. The callee `f` of `f()` passes
    // the implicit `this` of a member function.
    [[nodiscard]] static auto passes_by_value(const mention& value,
                                              const call_candidates& candidates) -> bool {
        const auto by_value = [&](const parameter& found) {
            return (found.is_variadic || !value.spread) &&
                (found.passing == passing_style::copy ||
                 found.passing == passing_style::move ||
                 found.passing == passing_style::forward);
        };
        return !candidates.cpp1_named &&
            candidates.all_bind(value.callee_of != nullptr ? 0 : value.argument, by_value);
    }

    [[nodiscard]] auto passes_by_value(const mention& value, scope_point point) const -> bool {
        return passes_by_value(value, candidates(value, point));
    }

    // Whether every candidate of the call that `value` is a whole argument
    // of, and at least one, takes it `inout`, other than as the `this` of a
    // virtual function, which has no ref-qualifier, and no unseen function may
    // be called. The callee `f` of `f()` passes the implicit `this` of a
    // member function.
    [[nodiscard]] static auto passes_inout(const mention& value,
                                           const call_candidates& candidates) -> bool {
        const auto inout = [&](const parameter& found) {
            return found.passing == passing_style::inout &&
                (found.name != "this" || found.this_specifier == virtual_specifier::none);
        };
        const auto argument = value.callee_of != nullptr ? 0 : value.argument;
        return !candidates.unseen_function &&
            (value.spread ? candidates.all_bind_spread(argument, inout)
                          : candidates.all_bind(argument, inout));
    }

    // Whether every candidate of the call that `value` is a whole argument
    // of, and at least one, takes it `move`, which binds only an rvalue, and
    // no unseen function may be called. The callee `f` of `f()` passes the
    // implicit `this` of a member function.
    [[nodiscard]] static auto passes_move(const mention& value,
                                          const call_candidates& candidates) -> bool {
        const auto move = [&](const parameter& found) {
            return found.passing == passing_style::move &&
                (found.name != "this" || found.this_specifier == virtual_specifier::none);
        };
        return (value.call != nullptr || value.callee_of != nullptr) && !value.spread &&
            !candidates.unseen_function && !candidates.cpp1_named &&
            candidates.all_bind(value.callee_of != nullptr ? 0 : value.argument, move);
    }

    // Whether a candidate of the call whose receiver is `value` takes it as
    // `inout this`, which an rvalue receiver would not call, and none as
    // `move this`, which it would: unless every candidate takes it `inout`,
    // which is `inout-last-use`, the receiver is not moved.
    [[nodiscard]] static auto may_take_inout_this(const mention& value,
                                                  const call_candidates& candidates) -> bool {
        const auto takes = [&](passing_style passing) {
            return candidates.any_binds(0, [&](const parameter& found) {
                return found.name == "this" && found.passing == passing;
            });
        };
        return (value.callee_of != nullptr || value.argument == 0) &&
            takes(passing_style::inout) && !takes(passing_style::move);
    }

private:
    const known_types& types_;
};

// What a statement, range or catch parameter refers to: the initializer or
// range it names, looked up at `at`, or nothing for one that is an object of
// its own, a `copy` parameter not of a type visibly a reference, one
// constructed from a list `(x: T = (args))` or a caught exception.
struct parameter_referent final {
    const parsed_expression* text = nullptr;
    scope_point at;
};
// The referents of a function's statement, range and catch parameters, and
// the types known in the program, by which a dereference `o*` of an object
// that owns its pointee refers into the object (`points_into_function`).
struct parameter_referents final {
    std::map<const parameter*, parameter_referent> parameters;
    const known_types* types = nullptr;
    // Whether the value of an expression whose type `types` does not know
    // holds its elements (`holds_elements`), by the compiler's types; null
    // before the compile.
    const std::function<bool(const expression_text&, const expression&)>* holds = nullptr;
};

// The member functions that return an iterator, a pair of iterators or a
// pointer into the object they are called on, or into the object a smart pointer owns (`get`).
constexpr auto iterator_members = std::array<std::string_view, 15>{
    "begin", "end", "cbegin", "cend", "rbegin", "rend", "crbegin", "crend", "find",
    "lower_bound", "upper_bound", "equal_range", "data", "c_str", "get"};

// The inserting member functions of a standard container that return an
// iterator into it or a pair of one and a `bool`.
constexpr auto inserting_members = std::array<std::string_view, 4>{
    "emplace", "try_emplace", "insert", "insert_or_assign"};

constexpr auto deduced_list_message = std::string_view{
    "a list '(...)' has no type to deduce the return type from - declare the return type, "
    "as '-> T'"};

constexpr auto dangling_capture_message = std::string_view{
    "this function expression outlives the function, so it cannot capture the address of, an "
    "iterator into, or a view into, a local variable or an 'in', 'copy', or 'move' parameter - "
    "capture a copy"};

// Calls `visit(text, span, point)` with each expression text of
// `declaration`, not of its members: statements, contracts, default
// arguments, a `requires` clause, an alias's value and an expression body
// (a concept's value too), with the statement or declaration that holds it and the scope point it is
// evaluated at. A body in `checked` is not visited, and is added to it.
template<class Visit>
auto visit_declaration_texts(const ir_declaration& declaration, const scope_model& scopes,
                             const Visit& visit, std::set<const function_body*>& checked)
    -> void {
    auto point = scope_point{};
    const auto check = [&](const parsed_expression& text, source_span span) {
        visit(text, span, point);
    };
    const auto check_contract = [&](const contract_clause& clause, source_span span) {
        for (const auto& flag : clause.flags) check(flag, span);
        check(contract_group_text(clause), span);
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
                check(form.text, value.span);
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
                check(form.next, value.span);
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
            check(parsed_expression{declaration.alias, false, false, false,
                                    declaration.alias_begin},
                  declaration.span);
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
        check(expression_body_text(declaration.body), declaration.span);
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

// safety.cpp
auto mention_span(const parsed_expression& text, const mention& value, source_span fallback)
    -> source_span;

// check/dangling.cpp
auto add_parameter_referents(const statement_list& statements, const scope_model& scopes,
                             parameter_referents& referents) -> void;
auto bound_name(const scope_model::entry& entry, const scope_model& scopes) -> std::string_view;
auto holds_elements(const type_id& type) -> bool;
[[nodiscard]] auto iterated_object(const expression_text& tree, const expression& node)
    -> const expression*;
[[nodiscard]] auto writes_through(const parameter& found) -> bool;
auto returns_into_function(const expression_text& tree, const expression* value,
                           const ir_declaration& function, const ir_program& program,
                           const scope_model& scopes,
                           scope_point at, bool reference,
                           const parameter_referents& referents = {}) -> bool;
auto returns_into_function(const parsed_expression& text, const ir_declaration& function,
                           const ir_program& program, const scope_model& scopes,
                           scope_point at, bool reference,
                           const parameter_referents& referents = {}) -> bool;
auto is_returned_list(const parsed_expression& text) -> bool;
auto check_forward_returns(const statement_list& statements, const ir_declaration& function,
                           const ir_program& program, const scope_model& scopes, const parameter_referents& referents,
                           bool reference, initialization_plan& plan,
                           std::vector<diagnostic>& diagnostics) -> void;
auto check_deduced_list_returns(const statement_list& statements,
                                std::vector<diagnostic>& diagnostics) -> void;
auto owned_return_message(const parsed_expression& text, const ir_declaration& function,
                          const scope_model& scopes, scope_point at,
                          const parameter_referents& referents = {}) -> std::string_view;
auto check_returns(const statement_list& statements, const ir_declaration& function,
                   const scope_model& scopes, const parameter_referents& referents,
                   std::vector<diagnostic>& diagnostics) -> void;
auto check_returned_views(const check_input& input, std::vector<diagnostic>& diagnostics) -> void;
auto captures_into_function(const expression_text& tree, const expression& value,
                            const ir_declaration& function,
                            const std::vector<function_expression>& expressions,
                            const scope_model& scopes, scope_point at,
                            const parameter_referents& referents) -> bool;
auto check_escaping_captures(const statement_list& statements, const ir_declaration& function,
                             const ir_program& program, const scope_model& scopes,
                             const parameter_referents& referents,
                             std::vector<diagnostic>& diagnostics) -> void;
auto is_view_type(const type_id& type, const scope_model& scopes, scope_point point) -> bool;
auto check_temporary_lifetimes(const ir_program& program, const known_types& types,
                               std::vector<diagnostic>& diagnostics) -> void;

// check/holder_sites.cpp
// The definite last uses (`flow::find_last_uses`), with the sites that
// `holder_sites` finds; `known_lvalue_callees` as for `analyze_safety`.
auto find_last_uses_with_holders(const ir_program& program, const scope_model& scopes,
                                 const known_callees& callees, const experiment_set& experiments,
                                 bool known_lvalue_callees, initialization_plan& plan,
                                 std::vector<diagnostic>& diagnostics) -> void;

// check/comparisons.cpp
auto check_comparisons(const ir_program& program, const scope_model& scopes,
                       std::vector<diagnostic>& diagnostics) -> void;

// check/language_rules.cpp
auto check_marked_arguments(const ir_program& program, const known_types& types,
                             std::vector<diagnostic>& diagnostics) -> void;
auto check_member_reads(const ir_program& program, const scope_model& scopes,
                        std::vector<diagnostic>& diagnostics) -> void;
auto check_namespace_object_reads(const ir_program& program, const scope_model& scopes,
                                  std::vector<diagnostic>& diagnostics) -> void;
auto check_namespace_names(const ir_program& program, const scope_model& scopes,
                           std::vector<diagnostic>& diagnostics) -> void;
auto check_own_initializers(const ir_program& program, const scope_model& scopes,
                            std::vector<diagnostic>& diagnostics) -> void;
auto check_template_signature_lambdas(const ir_program& program, const scope_model& scopes,
                                      std::vector<diagnostic>& diagnostics) -> void;
auto find_out_arguments(const ir_program& program, const known_callees& callees,
                        initialization_plan& plan) -> void;
auto check_uncaptured_names(const ir_program& program, const scope_model& scopes,
                            const name_table& names, std::vector<diagnostic>& diagnostics)
    -> void;
auto check_constant_captures(const ir_program& program, std::vector<diagnostic>& diagnostics)
    -> void;
auto check_capture_scopes(const ir_program& program, const scope_model& scopes,
                          const known_types& types, std::vector<diagnostic>& diagnostics)
    -> void;
auto check_deduced_lists(const ir_program& program, std::vector<diagnostic>& diagnostics)
    -> void;
auto check_deferred_references(const ir_program& program, const scope_model& scopes,
                               std::vector<diagnostic>& diagnostics) -> void;

}  // namespace cppfrontier::safety_detail
