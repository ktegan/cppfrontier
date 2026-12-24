#pragma once

#include <cppfrontier/ir.hpp>

#include <cstdint>
#include <map>
#include <set>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "chain.hpp"
#include "declaration_bindings.hpp"
#include "ir_walk.hpp"
#include "layout.hpp"
#include "lowering.hpp"
#include "scope_model.hpp"

// What is emitted before the other declarations, and the forms in which each
// declaration is rendered where the layout places it.

namespace cppfrontier {

// The type forward declarations come first, then (`defaults`) those types
// again with the template parameter defaults that name a Cpp2 type or object,
// which may be declared later, and the types whose template parameter types,
// constraints or `requires` clause name one, then the concepts, which may name those types, then
// (`late`) the forward declarations of types that a concept constrains, each
// in source order.
enum class type_stage : std::uint8_t { early, defaults, late };

// What the template heads of the types and the concepts name, which decides
// where a type is first declared and whether a concept is defined with the
// type declarations or in source order.
class type_heads final {
public:
    type_heads(const program_analyses& known, const program_layout& layout);
    type_heads(const type_heads&) = delete;
    auto operator=(const type_heads&) -> type_heads& = delete;

    // A concept that names what a Cpp1 line may declare, a function declared in
    // place after a using-directive, a using-declaration's name, a type that a
    // concept constrains, which is declared after the concepts, or such a
    // concept.
    [[nodiscard]] auto is_late_concept(const ir_declaration& declaration) const -> bool {
        return late_concepts_.contains(declaration.symbol);
    }
    // `concepts` and those that name them, transitively.
    [[nodiscard]] auto with_users(std::vector<symbol_id> concepts) const
        -> std::unordered_set<symbol_id>;
    // The concepts that `declaration` names, by its bindings: with `head` only
    // those in its template head, with `signature` those in its template head
    // or signature.
    [[nodiscard]] auto named_concepts(const ir_declaration& declaration, bool head,
                                      bool signature = false) const -> std::vector<symbol_id>;
    // Whether the signature of `declaration` names a concept.
    [[nodiscard]] auto is_constrained_type(const ir_declaration& declaration) const -> bool;
    // Whether the template head of `declaration` names a namespace object or
    // function, or what a Cpp1 line or using-declaration declares.
    [[nodiscard]] auto has_late_head(const ir_declaration& declaration) const -> bool;
    // A type whose template head or `requires` clause names a Cpp2 type, which
    // it may need complete, or what a Cpp1 line or a using-declaration may
    // declare, or whose template parameter defaults name that or a function
    // declared in place, after a using-directive. So is a type whose template
    // head or `requires` clause calls a UFCS function object, which the
    // dependency graph orders.
    [[nodiscard]] auto has_undeclared_head(const ir_declaration& declaration) const -> bool;
    // Whether the template parameter defaults of `declaration` name a Cpp2
    // type, a namespace object or function, or what a Cpp1 line or
    // using-declaration declares.
    [[nodiscard]] auto has_late_defaults(const ir_declaration& declaration) const -> bool;

private:
    // Whether a binding in the template head of `declaration`, in its
    // parameters' defaults or, without `defaults`, outside them, satisfies
    // `predicate(binding, layout_.bound_to(binding))`.
    [[nodiscard]] auto names_in_head(const ir_declaration& declaration, bool defaults,
                                     const auto& predicate) const -> bool;
    const ir_detail::emitted_declarations declarations_;
    const program_layout& layout_;
    const cpp1_neighbors& neighbors_;
    const declaration_bindings& bindings_;
    // The concepts, the concepts that name each, and those that are late.
    std::unordered_set<symbol_id> concepts_;
    std::unordered_map<symbol_id, std::vector<symbol_id>> users_;
    std::unordered_set<symbol_id> late_concepts_;
    // The types whose template heads or signatures name a concept.
    std::unordered_set<symbol_id> constrained_;
    // The types whose template heads or `requires` clauses call a UFCS
    // function object, or whose template heads name what a later Cpp1 line declares.
    std::set<const ir_declaration*> undeclared_heads_;
};

// What is emitted with the type declarations, before every other declaration:
// the concepts that are not defined in source order, and the type aliases and
// constants defined early.
//
// A namespace-scope type alias or `==` constant that a concept or the template
// head or `requires` clause of a type names is defined after the type
// declarations, before those, with the aliases and constants it names, when
// no Cpp1 line before it may declare what it names and it names no other
// object, function or Cpp1 declaration, nor a type declared after it, and, if
// a constant, no type. So is every type alias that can be, as the types it
// names are declared there, so that it is ordered like a type.
class early_definitions final {
public:
    // A declaration with the namespaces that enclose it.
    struct namespace_member final {
        const ir_declaration* declaration = nullptr;
        std::vector<const ir_declaration*> path;
    };

    early_definitions(const program_analyses& known, const program_layout& layout,
                      const type_heads& heads, std::uint32_t code_begin);
    early_definitions(const early_definitions&) = delete;
    auto operator=(const early_definitions&) -> early_definitions& = delete;

    // Whether the namespace member `declaration` is declared or defined early.
    [[nodiscard]] auto is_moved(const ir_declaration& declaration) const -> bool {
        return moved_.contains(&declaration);
    }
    // The type aliases and constants defined early, in order: those that the
    // types and the concepts name, then the other type aliases.
    [[nodiscard]] auto definitions() const -> const std::vector<const namespace_member*>& {
        return definitions_;
    }
    // The concepts that are not late, in source order, each after the later
    // ones it names.
    [[nodiscard]] auto concepts() const -> const std::vector<const namespace_member*>& {
        return ordered_concepts_;
    }
    // Whether the concept `declaration` is defined in source order: a late
    // one (`type_heads::is_late_concept`), one that names a type alias or
    // constant not defined early, calls a UFCS function object or names a
    // declaration of a later Cpp1 line, which the dependency graph orders, or
    // one that names such a concept.
    [[nodiscard]] auto is_late_concept(const ir_declaration& declaration) const -> bool {
        return heads_.is_late_concept(declaration) || late_concepts_.contains(declaration.symbol);
    }
    // Whether the type `declaration` is first declared with its definition:
    // one with an undeclared head (`type_heads::has_undeclared_head`), or
    // whose template head, `requires` clause or template parameter defaults
    // name a late concept, or an alias or constant not defined early.
    [[nodiscard]] auto is_declared_at_definition(const ir_declaration& declaration) const -> bool {
        return declared_at_definition_.contains(&declaration);
    }

private:
    // A candidate and the others declared with its name in its scope, as in
    // the other branch of a conditional region.
    using candidate_group = std::vector<const namespace_member*>;
    // Finds the concepts that may be defined early, and the candidates.
    auto collect(const ir_declaration& declaration, std::vector<const ir_declaration*>& path) -> void;
    // Defines `root` early, if it can be and is not yet, after the candidates it names.
    auto define(const namespace_member& root) -> void;
    // Defines early what the signature of the type or concept `declaration`
    // names, or the text of a concept.
    auto define_named_by(const ir_declaration& declaration) -> void;
    // The type aliases that may be defined early, in source order.
    [[nodiscard]] auto type_aliases() const -> std::vector<const namespace_member*>;
    // Finds the concepts and the types that name a candidate not defined early.
    auto find_late_concepts() -> void;
    auto find_declared_at_definition() -> void;
    auto order_concepts() -> void;
    // The candidates that `declaration` names, each with the others of its
    // name in its scope, in source order: by its bindings, with `head` only
    // those in its template head.
    [[nodiscard]] auto named_candidates(const ir_declaration& declaration, bool head) const
        -> std::vector<candidate_group>;
    // Whether the type alias `alias` names a type declared here, directly or
    // through other aliases, whose members it then needs complete.
    [[nodiscard]] auto aliases_type_here(const ir_declaration& alias) const -> bool;
    // Whether `declaration` is defined early; one being decided is not.
    auto decide_early(const ir_declaration& declaration) -> nested_call<bool>;
    // Whether one of `groups` has no candidate defined early.
    [[nodiscard]] auto names_late_candidate(const std::vector<candidate_group>& groups) const -> bool;

    const ir_detail::emitted_declarations declarations_;
    const type_heads& heads_;
    const cpp1_neighbors& neighbors_;
    const scope_model& scopes_;
    const declaration_bindings& bindings_;
    std::uint32_t code_begin_ = 0;
    // The concepts that `heads_` does not make late, in source order, and
    // their indexes by symbol.
    std::vector<namespace_member> concepts_;
    std::unordered_map<symbol_id, std::size_t> concept_of_;
    // The type aliases and constants that may be defined early, by name and
    // by symbol.
    std::multimap<std::string, namespace_member> candidates_;
    std::unordered_map<symbol_id, const namespace_member*> candidate_of_;
    // The types first declared after the type declarations.
    std::unordered_set<symbol_id> types_declared_late_;
    // Each candidate decided, with whether it is defined early.
    std::map<const ir_declaration*, bool> early_;
    // The aliases `aliases_type_here` is following.
    mutable chain<const ir_declaration*> aliasing_;
    std::vector<const namespace_member*> definitions_;
    std::vector<const namespace_member*> ordered_concepts_;
    std::unordered_set<symbol_id> late_concepts_;
    std::unordered_set<const ir_declaration*> declared_at_definition_;
    // The using-directives written first, and the declarations of `definitions_`.
    std::unordered_set<const ir_declaration*> moved_;
};

// The forms in which a declaration is rendered where the layout places it.
class declaration_forms final {
public:
    declaration_forms(const program_analyses& known, const program_layout& layout,
                      const type_heads& heads, const early_definitions& early,
                      const lowering_options& options)
        : layout_{layout}, heads_{heads}, early_{early}, options_{options},
          context_{options.lowering()}, scopes_{known.scopes},
          returns_space_{context_.named_return_space} {}
    declaration_forms(const declaration_forms&) = delete;
    auto operator=(const declaration_forms&) -> declaration_forms& = delete;

    // The forward declarations of `stage` in `declaration`, in its namespaces.
    [[nodiscard]] auto type_declarations(const ir_declaration& declaration, type_stage stage) const
        -> line_text;
    // What declares or defines `declaration` where it is in the source order.
    // With `ahead_of`, the declaration is defined ahead of that one. With
    // `late`, a type defined late is rendered, which is otherwise left to the
    // definitions.
    [[nodiscard]] auto definition(const ir_declaration& declaration,
                                  const ir_declaration* ahead_of = nullptr, bool late = false) const
        -> line_text;
    // What defines the alias, constant or concept `declaration` early (`early_definitions`).
    [[nodiscard]] auto early_definition(const ir_declaration& declaration) const -> line_text {
        return is_concept(declaration) ? render_declaration(declaration, options_)
                                       : definition(declaration);
    }

private:
    const program_layout& layout_;
    const type_heads& heads_;
    const early_definitions& early_;
    const lowering_options& options_;
    const lowering_context& context_;
    const scope_model& scopes_;
    std::string_view returns_space_;
};

}
