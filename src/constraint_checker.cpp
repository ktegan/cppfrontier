#include <cppfrontier/pipeline.hpp>
#include "check/check.hpp"

#include <string>
#include <string_view>

#include "ir_walk.hpp"
#include "scope_model.hpp"

namespace cppfrontier {
namespace {

constexpr auto constraint_not_concept_code = "constraint-not-concept";

// The name of `type` without template arguments, such as `n::C` for `n::C<int>`.
auto unqualified_spelling(const type_id& type) -> std::string {
    auto result = std::string{type.is_global ? "::" : ""};
    for (const auto& component : type.components) {
        if (&component != &type.components.front()) result += "::";
        result += component.identifier;
    }
    return result;
}

class constraint_checker final {
public:
    explicit constraint_checker(const scope_model& scopes) : scopes_{scopes} {}

    // Checks the constraint of `type`, or of the `_` that `*_` or `const _`
    // holds, written at `point`.
    auto check(const type_id& type, scope_point point) -> void {
        if (const auto* constraint = type.constraint()) check_constraint(*constraint, point, "_");
        if ((type.kind == type_kind::pointer || type.kind == type_kind::constant ||
             type.kind == type_kind::pack) && !type.children.empty()) {
            check(type.children.front(), point);
        }
    }

    // Checks `constraint` of `subject`, written at `point`; each operand of
    // `A & B` or `A | B` is a constraint of its own.
    auto check_constraint(const type_id& constraint, scope_point point, std::string_view subject)
        -> void {
        if (constraint.is_operator()) {
            for (const auto& operand : constraint.children) {
                check_constraint(operand, point, subject);
            }
            return;
        }
        if (constraint.span.begin.line == 0) return;
        const auto is_type_keyword = constraint.kind == type_kind::name &&
            !constraint.is_global && constraint.components.size() == 1 &&
            constraint.components.front().identifier == "type";
        if (constraint.kind == type_kind::name && !is_type_keyword) {
            if (point.valid()) check_concept(constraint, point, subject);
            return;
        }
        // Only a name can be a concept: `type`, a fundamental, pointer, `const`,
        // function or `decltype` type, or a deduced one, cannot.
        if (constraint.kind != type_kind::cpp1 && constraint.kind != type_kind::none) {
            report(constraint_not_concept_code, constraint,
                   "'" + constraint.text + "' is not a concept, so it cannot constrain '" +
                       std::string{subject} + "'");
        }
    }

    // Reports a template parameter of the type `declaration` that a member of
    // a base that is not dependent hides in Cpp1, where the two readings of
    // its name in the type differ.
    auto check_hidden_parameter(const ir_declaration& declaration, const template_parameter& value,
                                scope_point inside) -> void {
        if (declaration.kind != declaration_kind::type || value.name.empty() ||
            scopes_.nondependent_base_member(inside, value.name) == nullptr) {
            return;
        }
        diagnostics_.push_back({"base-member-hides-template-parameter", diagnostic_severity::error,
            value.name_span, "a member '" + value.name + "' of a base hides the template parameter '" +
                value.name + "' in Cpp1 - rename one"});
    }

    [[nodiscard]] auto diagnostics() && -> std::vector<diagnostic> {
        return std::move(diagnostics_);
    }

private:
    auto check_concept(const type_id& constraint, scope_point point, std::string_view subject)
        -> void {
        const auto* found = scopes_.lookup(unqualified_spelling(constraint), point);
        if (found != nullptr) found = scopes_.resolve(*found);
        // Names declared outside this translation unit are left to the Cpp1 compiler.
        if (found == nullptr) return;
        using kind = scope_model::entry_kind;
        switch (found->kind) {
        case kind::type:
        case kind::object:
        case kind::function:
        case kind::namespace_node:
        case kind::parameter:
        case kind::statement_parameter:
            report(constraint_not_concept_code, constraint,
                   "'" + constraint.text + "' is not a concept, so it cannot constrain '" +
                       std::string{subject} + "'");
            return;
        default: return;
        }
    }

    auto report(std::string_view code, const type_id& type, std::string message) -> void {
        diagnostics_.push_back({std::string{code}, diagnostic_severity::error, type.span,
                                std::move(message)});
    }

    const scope_model& scopes_;
    std::vector<diagnostic> diagnostics_;
};

}

auto check_constraints(const check_input& input, std::vector<diagnostic>& diagnostics) -> void {
    const auto& program = input.program;
    const auto& scopes = input.scopes;
    auto checker = constraint_checker{scopes};
    ir_detail::visit_declarations(program.declarations,
        [&](const ir_declaration& declaration) {
            const auto inside = scopes.inside(declaration.symbol);
            checker.check(declaration.type, inside);
            for (const auto& value : declaration.template_parameters) {
                checker.check_hidden_parameter(declaration, value, inside);
                checker.check_constraint(value.constraint, inside, value.name);
                checker.check(value.type, inside);
            }
            for (const auto& value : declaration.parameters) checker.check(value.type, inside);
            for (const auto& value : declaration.named_returns) {
                checker.check(value.value.type, inside);
            }
        },
        [&](const statement& value) {
            const auto point = scopes.at(value);
            if (const auto* form = std::get_if<statement::declaration_form>(&value.form);
                form != nullptr && form->declaration) {
                checker.check(form->declaration->type, point);
            }
            else if (const auto* block = std::get_if<statement::block_form>(&value.form)) {
                for (const auto& parameter : block->parameters) {
                    checker.check(parameter.value.type, scopes.at(parameter));
                }
                for (const auto& handler : block->handlers) checker.check(handler.caught.type, point);
            }
            else if (const auto* loop = std::get_if<statement::loop_form>(&value.form);
                     loop != nullptr && loop->range_parameter) {
                checker.check(loop->range_parameter->type, point);
            }
        });
    const auto found = std::move(checker).diagnostics();
    diagnostics.insert(diagnostics.end(), found.begin(), found.end());
}

}
