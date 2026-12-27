#pragma once

// Which declaration's Clang contexts code is bound in, and the walk over the
// declarations in each of them, for the typed checks.

#include <cppfrontier/ir.hpp>

#include <functional>
#include <optional>
#include <set>
#include <vector>

#include "../generated_members.hpp"
#include "../ir_walk.hpp"
#include "../source_nodes.hpp"
#include "unit.hpp"

namespace cppfrontier {

// A declaration in one of the contexts its code is bound in.
struct bound_declaration final {
    const ir_declaration& declaration;
    // Whether its body is checked with it: a generated member may share its
    // source member's body, which is checked once.
    bool body = false;
    context_id context = pattern_context;
    // Whether the code is bound in instantiations too, of which a context
    // that does not know a fact leaves it to the one that does.
    bool instantiated = false;
};

class typed_entities final {
public:
    explicit typed_entities(const ir_program& program) : program_{program} {
        mark_templates(program.declarations, false);
        ir_detail::visit_declarations(program.declarations, [&](const ir_declaration& value) {
            if (!is_function_expression_name(value.name) && value.span.begin.column < generated_column) {
                written_.push_back(&value);
            }
        });
    }

    // `declaration`, or for a function expression the innermost other
    // declaration whose span holds it.
    [[nodiscard]] auto enclosing(const ir_declaration& declaration) const -> const ir_declaration* {
        if (!is_function_expression_name(declaration.name)) return &declaration;
        const auto contains = [](source_span outer, source_span inner) {
            return outer.begin <= inner.begin && inner.end <= outer.end;
        };
        const ir_declaration* found = nullptr;
        for (const auto* value : written_) {
            if (!contains(value->span, declaration.span)) continue;
            if (found == nullptr || contains(found->span, value->span)) found = value;
        }
        return found;
    }

    // The declaration whose contexts the code of `declaration` is bound in.
    [[nodiscard]] auto entity_of(const ir_declaration& declaration) const -> std::optional<cpp2_ref> {
        const auto* found = enclosing(declaration);
        return found != nullptr ? declaration_node(*found) : std::nullopt;
    }

    // Whether the code of `declaration` is in a template, whose pattern
    // Clang binds only where it does not depend on the template's parameters.
    [[nodiscard]] auto templated(const ir_declaration& declaration) const -> bool {
        const auto* found = enclosing(declaration);
        return found == nullptr || templated_.contains(found);
    }

    // The diagnostics that `check(bound_declaration)` returns for each declaration
    // that `accepts` and each context its code is bound in, those reported
    // in several contexts once.
    template<class Accepts, class Check>
    [[nodiscard]] auto check_each(const facts& known, const Accepts& accepts, const Check& check) const
        -> std::vector<diagnostic> {
        auto result = std::vector<diagnostic>{};
        auto bodies = std::set<const function_body*>{};
        ir_detail::visit_declarations(program_.declarations, [&](const ir_declaration& declaration) {
            if (!std::invoke(accepts, declaration)) return;
            const auto body = declaration.function_statements &&
                bodies.insert(declaration.function_statements.get()).second;
            const auto entity = entity_of(declaration);
            const auto instantiated = entity && known.contexts(*entity).size() > 1;
            const auto run = [&](context_id context) {
                return check(bound_declaration{declaration, body, context, instantiated});
            };
            const auto found = entity ? for_each_instantiation(known, *entity, run) : run(pattern_context);
            result.insert(result.end(), found.begin(), found.end());
        });
        return result;
    }

private:
    const ir_program& program_;
    // The declarations written in the source, other than function expressions.
    std::vector<const ir_declaration*> written_;
    std::set<const ir_declaration*> templated_;

    auto mark_templates(const std::vector<ir_declaration>& declarations, bool inside) -> void {
        for (const auto& declaration : declarations) {
            const auto templated = inside || !declaration.template_parameters.empty();
            if (templated) templated_.insert(&declaration);
            mark_templates(declaration.members, templated);
        }
    }
};

}
