#pragma once

#include <cppfrontier/ast.hpp>
#include <cppfrontier/ir.hpp>

#include <map>
#include <optional>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "declaration_bindings.hpp"
#include "layout.hpp"

// The operator functions that a declaration needs, which its bindings do not
// show, for the order of the output (piece_graph.cpp).

namespace cppfrontier {

// The operator functions that a declaration may call where it is defined.
struct operator_needs final {
    std::vector<std::pair<const ir_declaration*, binding_need>> functions;
    // Where each is in `functions`.
    std::unordered_map<const ir_declaration*, std::size_t> indexes;
    // The names of the calls that may call any function of their name.
    std::map<std::string, binding_need> any_named;
    // Those of `functions` that a call of known operand types calls.
    std::unordered_set<const ir_declaration*> certain;
    // Those that a `sizeof` or `alignof` in a signature calls, which needs the
    // types of the operator's signature complete, as a default argument's call does.
    std::unordered_set<const ir_declaration*> measured;
};

class operator_need_finder final {
public:
    operator_need_finder(const program_analyses& known, const program_layout& layout,
                         const lowering_context& context)
        : scan_{known.scan}, bindings_{known.bindings}, layout_{layout}, context_{context} {}
    operator_need_finder(const operator_need_finder&) = delete;
    auto operator=(const operator_need_finder&) -> operator_need_finder& = delete;

    // What `declaration` needs: for a type, the operators its constants may
    // call, at any depth, which Cpp1 may evaluate in the type or right after
    // it, but not those of a constant defined after the types, and for a
    // namespace, those of its members.
    [[nodiscard]] auto needs_of(const ir_declaration& declaration, binding_need need) const
        -> operator_needs;
    // What the declaration of the function `declaration` needs: the
    // operators called in its types, default arguments and `requires` clause.
    [[nodiscard]] auto signature_needs_of(const ir_declaration& declaration,
                                          binding_need need) const -> operator_needs;
    // The operator functions that the source of `value`, or its part
    // `part`, may call (`declaration_scan::operator_targets`), with those
    // that the values of the alias templates it names may call, which a use
    // instantiates.
    [[nodiscard]] auto targets(const ir_declaration& value, std::optional<source_span> part,
                               std::unordered_set<const ir_declaration*>* certain) const
        -> operator_callees;

private:
    auto add(const ir_declaration& value, binding_need need, operator_needs& result,
             std::optional<source_span> part = std::nullopt) const -> void;
    auto add_definition(const ir_declaration& declaration, binding_need need,
                        operator_needs& result) const -> void;
    auto add_signature(const ir_declaration& declaration, binding_need need,
                       operator_needs& result) const -> void;
    // The alias templates that the bindings of `value` name, by where.
    [[nodiscard]] auto alias_templates_named(const ir_declaration& value) const
        -> const std::vector<std::pair<source_order, const ir_declaration*>>&;
    // The operands of the `sizeof`s and `alignof`s in the source text `span`.
    [[nodiscard]] auto measured_operands(const source_span& span) const -> std::vector<source_span>;

    const declaration_scan& scan_;
    const declaration_bindings& bindings_;
    const program_layout& layout_;
    const lowering_context& context_;
    mutable std::unordered_map<const ir_declaration*,
                               std::vector<std::pair<source_order, const ir_declaration*>>>
        alias_templates_named_;
};

}
