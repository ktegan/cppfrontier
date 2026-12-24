#pragma once

#include <cstddef>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include <cppfrontier/diagnostic.hpp>
#include <cppfrontier/ir.hpp>

#include "generated_members.hpp"

namespace cppfrontier {

struct trait_info final {
    std::string name;
    // `::geo::Shape`.
    std::string qualified_name;
    // The functions of the traits it requires, then its own.
    std::vector<trait_function> functions;
    // The associated types of the traits it requires, then its own.
    std::vector<associated_type> associated;
    // The qualified names of the traits it requires, directly or not.
    std::vector<std::string> required;
    // Its members `this: T;` that name no trait, or one that requires it, and
    // `Item: T;` that name neither a trait nor a concept.
    std::vector<symbol_id> invalid_requirements;
};

// The `@trait` types of a program, by symbol, and the trait that each `@impl`
// names, by the symbol of its type and its position in the metafunctions.
struct trait_table final {
    using impl_key = std::pair<symbol_id, std::size_t>;
    std::map<symbol_id, trait_info> traits;
    std::map<impl_key, symbol_id> named;
    // Each `@impl` whose trait this translation unit does not declare, as a
    // Cpp1 concept.
    std::set<impl_key> undeclared;
    // Each `@impl` of a trait for a type that an earlier one implements it for.
    std::set<impl_key> repeated;

    [[nodiscard]] auto named_by(const ir_declaration& type, std::size_t index) const
        -> const trait_info*;
};

// Collects the traits of `program` before reflection, and resolves the trait
// each `@impl` names where it is declared.
[[nodiscard]] auto collect_traits(const ir_program& program) -> trait_table;

// `@trait`: `type`, declared in `parent` (null at file scope), becomes the
// concept `Trait`, preceded by the concept `Trait_implemented`, the types
// `Trait_types`, `Trait_Item` for each associated type `Item` and `Trait_calls`,
// and, when it provides functions, `Trait_defaults`, and followed by the types `Trait_archetype` and
// `dyn_Trait` and the namespace `Trait_functions`, all generated as Cpp2.
[[nodiscard]] auto apply_trait(ir_program& program, ir_declaration& type,
                               const ir_declaration* parent, const trait_table& traits,
                               const experiment_set& experiments,
                               std::vector<diagnostic>& diagnostics) -> surrounding_declarations;

// The metafunction `index` of `type`, declared in `parent` (null at file scope):
// `@impl<Trait>` implements the trait by the members of `type`, and adds the
// functions that the trait provides and `type` does not declare.
// `@impl<Trait, Type>` implements it for `Type`, by the members of `Type`, and
// the static functions that `type` declares, each taking the instance first;
// the returned function `__cpp2_implements` leads to them. Trailing
// `static_assert`s check that each function is there.
// `in_template` is whether a template encloses `type`.
[[nodiscard]] auto apply_impl(ir_program& program, ir_declaration& type,
                              const ir_declaration* parent, std::size_t index, bool in_template,
                              const trait_table& traits, const experiment_set& experiments,
                              std::vector<diagnostic>& diagnostics)
    -> std::optional<surrounding_declarations>;

// After reflection: diagnoses a trait used as the type of an object, parameter
// or return value, and adds a trailing check to each namespace-scope function
// template whose template parameters are all traits, which instantiates its
// body with the traits' archetypes.
auto check_trait_uses(ir_program& program, const trait_table& traits,
                      std::vector<diagnostic>& diagnostics) -> void;

}
