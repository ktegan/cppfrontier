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

// A template parameter of a generic trait.
struct trait_parameter final {
    // Its name, or its argument in an instance of the trait.
    std::string name;
    // `i32` in `N: i32`; empty for `T` and `T: Show`.
    std::string type;
    // The trait or concept `Show`, declared in Cpp2 or the standard library's,
    // that its argument satisfies.
    trait_instance bound;
    bool is_bounded_by_trait = false;
    // Its default, which may name `Self` and the parameters before it.
    std::string default_argument;
};

// A trait, or an instance of a generic one, `Into<int>`.
struct trait_info final {
    symbol_id symbol = invalid_symbol;
    std::string name;
    // `::geo::Shape`.
    std::string qualified_name;
    std::vector<trait_parameter> parameters;
    // The functions of the traits it requires, then its own.
    std::vector<trait_function> functions;
    // The associated types of the traits it requires, then its own.
    std::vector<associated_type> associated;
    // The traits it requires, directly or not.
    std::vector<trait_instance> required;
    // What is wrong with a member `this: T;` or `Item: T;`, by its symbol.
    std::map<symbol_id, std::string> invalid_requirements;

    // The names or arguments of its parameters, `T` and `N`.
    [[nodiscard]] auto arguments() const -> std::vector<std::string>;
    // `Into<int>`, for a diagnostic.
    [[nodiscard]] auto described() const -> std::string;
    // Why it has no `dyn_Trait`, whose functions could not call those of the
    // held object; empty if it has one.
    [[nodiscard]] auto not_dyn() const -> std::string;
};

// The `@trait` types of a program, by symbol, and the trait, or instance of a
// generic one, that each `@impl` names, by the symbol of its type and its
// position in the metafunctions.
struct trait_table final {
    using impl_key = std::pair<symbol_id, std::size_t>;
    std::map<symbol_id, trait_info> traits;
    std::map<impl_key, trait_info> named;
    // What is wrong with the template arguments of the trait an `@impl` names.
    std::map<impl_key, std::string> misapplied;
    // Each `@impl` whose trait this translation unit does not declare, as a
    // Cpp1 concept.
    std::set<impl_key> undeclared;
    // Each `@impl` of a trait for a type that an earlier one implements it for.
    std::set<impl_key> repeated;
    // Each `@impl<Trait, Type>` that is a template in the namespace of neither
    // the trait nor a type that the two name.
    std::set<symbol_id> foreign;
    // For each `@impl<Trait, Type>` that is a template, the archetypes of the
    // traits that bound its parameters, for which it is checked; empty if a
    // parameter has none.
    std::map<symbol_id, std::vector<std::string>> archetypes;

    [[nodiscard]] auto named_by(const ir_declaration& type, std::size_t index) const
        -> const trait_info*;
};

// Collects the traits of `program` before reflection, and resolves the trait
// each `@impl` names where it is declared.
[[nodiscard]] auto collect_traits(const ir_program& program) -> trait_table;

// `@trait`: `type`, declared in `parent` (null at file scope), becomes the
// concept `Trait`, preceded by the concept `Trait_implemented`, the types
// `Trait_types`, `Trait_Item` for each associated type `Item` and `Trait_calls`,
// `Trait_any` and `Trait_only` for a generic trait, and, when it provides
// functions, `Trait_defaults`, and followed by the types `Trait_archetype` and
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

// Declares, in each namespace where a trait of another namespace is in scope,
// by a using-declaration or as a bound, the operator functions generated for
// it, `using ::lib::operator+;`, since `a + b` finds none by the trait.
auto declare_trait_operators(ir_program& program, const trait_table& traits,
                             const experiment_set& experiments,
                             std::vector<diagnostic>& diagnostics) -> void;

}
