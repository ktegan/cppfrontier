#pragma once

// Which declaration's Clang contexts code is bound in, for the typed checks.

#include <cppfrontier/ir.hpp>

#include <optional>
#include <set>

#include "../generated_members.hpp"
#include "../ir_walk.hpp"
#include "../source_nodes.hpp"

namespace cppfrontier {

class typed_entities final {
public:
    explicit typed_entities(const ir_program& program) : program_{program} {
        mark_templates(program.declarations, false);
    }

    // `declaration`, or for a function expression the innermost other
    // declaration whose span holds it.
    [[nodiscard]] auto enclosing(const ir_declaration& declaration) const -> const ir_declaration* {
        if (!is_function_expression_name(declaration.name)) return &declaration;
        const auto contains = [](source_span outer, source_span inner) {
            return outer.begin <= inner.begin && inner.end <= outer.end;
        };
        const ir_declaration* found = nullptr;
        ir_detail::visit_declarations(program_.declarations, [&](const ir_declaration& value) {
            if (is_function_expression_name(value.name) || value.span.begin.column >= generated_column ||
                !contains(value.span, declaration.span)) {
                return;
            }
            if (found == nullptr || contains(found->span, value.span)) found = &value;
        });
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

private:
    const ir_program& program_;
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
