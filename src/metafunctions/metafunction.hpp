#pragma once

// What a metafunction is applied with.

#include <cppfrontier/pipeline.hpp>

#include "../generated_members.hpp"
#include "../trait_metafunction.hpp"

#include <cstdint>
#include <map>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace cppfrontier::reflection_detail {

// The names of the type aliases a program declares, `R: type == cpp1_ref<int>;`.
using alias_names = std::set<std::string, std::less<>>;

// Whether a type is partially ordered (`is_partially_ordered`), by its symbol
// and whether each of its template arguments is.
using partially_ordered_types = std::map<std::pair<symbol_id, std::string>, bool>;

// What is generated for a type after its metafunctions have run.
enum class member_generation : std::uint8_t {
    all,             // the value set, implicit special members and member initialization
    initialization,  // member initialization only, for the Cpp1 defaults of `@cpp1_rule_of_zero` and `@enum`
    memberwise,      // for `@struct`: member initialization, or all when a later metafunction copies it
    none,            // nothing: the concept a `@trait` becomes, `@impl<Trait, Type>` markers, the alias a `@unit` becomes
};

// What reflecting the types of one program shares.
struct reflection_state final {
    ir_program& program;
    const experiment_set& experiments;
    std::vector<diagnostic>& diagnostics;
    // The `@trait` types of the program, for `@impl`.
    trait_table traits;
    // The names of the program's type aliases.
    alias_names aliases;
    partially_ordered_types partially_ordered;
    // The types reflected or being reflected.
    std::set<symbol_id> reflected;
    // Members to add to an enclosing namespace once every type is reflected.
    std::vector<std::pair<ir_declaration*, ir_declaration>> namespace_members;
    // Declarations to insert around the declaration with the given symbol, in
    // its scope, once every type is reflected.
    std::vector<std::pair<symbol_id, surrounding_declarations>> surrounding;
};

// What a metafunction applies to: `type`, declared in `parent` (null at file
// scope), and named `name` there.
struct metafunction_context final {
    reflection_state& state;
    ir_declaration& type;
    ir_declaration* parent;
    std::string_view name;
    // Lowered by a metafunction that leaves members to Cpp1, `lowered_by`.
    member_generation generation = member_generation::all;
    std::string_view lowered_by;
    // The position of the metafunction being applied in `type.metafunctions`.
    std::size_t index = 0;
    // The names of the functions earlier `@delegate`s of `type` forwarded.
    std::vector<std::string> delegated;

    [[nodiscard]] auto use() const -> const metafunction_use& { return type.metafunctions[index]; }

    // Where the first argument is written, or the type.
    [[nodiscard]] auto argument_span() const -> source_span {
        return use().arguments.empty() ? type.span : use().arguments.front().span;
    }

    auto lower(member_generation value) -> void {
        if (value <= generation) return;
        generation = value;
        lowered_by = name;
    }
};

// Reports a metafunction that makes the type not copyable after one that left
// the special members to Cpp1, which copies it.
[[nodiscard]] auto leaves_type_copyable(metafunction_context& context) -> bool;

// Reflects the generated `type` after its nested types, as `apply_reflection`
// visits types.
auto reflect_nested(metafunction_context& context, ir_declaration& type, ir_declaration* parent) -> void;

// Reflects the types a metafunction generated in `context.type`, which were
// added after reflection visited its nested types.
auto reflect_generated_types(metafunction_context& context) -> void;

}
