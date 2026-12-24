#pragma once

#include <cppfrontier/ir.hpp>

#include <map>
#include <optional>
#include <set>
#include <unordered_map>
#include <vector>

#include "lowering_context.hpp"

// Where the members of a type are defined, and in which order, by the
// bindings of their names: the decisions that lowering and the layout of the
// output share, which render no text.

namespace cppfrontier {

// A type whose members are being rendered, and the type enclosing it.
struct enclosing_type final {
    const ir_declaration* type = nullptr;
    const enclosing_type* outer = nullptr;
};

using declaration_set = std::set<const ir_declaration*>;

// Which types, members and aliases are defined late, early or where they are
// declared (`program_layout`).
struct declaration_placement final {
    // A nested type of a namespace-scope type that holds whole a type outside
    // it that needs it complete, as one deriving from it, or such a nested
    // type, is declared in it and defined after that outside type, unless, in
    // a namespace, that outside type is not in the same block.
    declaration_set nested_types_defined_late;
    // The namespace-scope types whose data members, bases or template heads,
    // at any depth of nesting, need a declaration defined late defined, or
    // such a type complete: each is defined with the definitions, after it.
    declaration_set types_defined_late;
    // A constexpr member function that names nothing declared later is defined
    // in its type (see `program_layout::is_defined_in_place`); these are the
    // others. Its body sees the types in its outermost enclosing type
    // complete, but those defined after their enclosing type, and the types
    // declared before that type that do not need it complete, directly or
    // through others. A member whose result type is deduced cannot be called
    // in its outermost type before its definition, so one naming a later such
    // member, or one defined late, is defined late too.
    declaration_set members_defined_late;
    // A member function whose result type is deduced and that a Cpp1 line,
    // object type, data member or type alias names is likewise defined in its
    // type, so that it can call it.
    declaration_set deduced_members_in_class;
    // A member function in a type template nested in a type, whose requires
    // clause names a member of an enclosing type, is defined in its class,
    // whatever it names: out of line the clause, ahead of the class name,
    // cannot see that member, and a qualified copy is another constraint.
    declaration_set members_in_constrained_class;
    // An object alias of its own type is defined right after its outermost
    // type, so that a constant after that type can evaluate it, when the
    // type's constexpr functions are defined in it and the alias names, or
    // uses the operator token of, no function but a member and nothing
    // declared later but the types in that outermost type.
    declaration_set aliases_defined_early;
};

// The declarations of a program by symbol, each with the declaration that
// declares it, which lowering's decisions by bindings read.
class declaration_index final {
public:
    explicit declaration_index(const ir_program& program);
    declaration_index(const declaration_index&) = delete;
    auto operator=(const declaration_index&) -> declaration_index& = delete;

    // The declaration of `symbol`; null if none.
    [[nodiscard]] auto of(symbol_id symbol) const -> const ir_declaration*;
    // The declaration that declares `declaration`; null at file scope.
    [[nodiscard]] auto parent(const ir_declaration& declaration) const -> const ir_declaration*;
    // Whether `inner` is `outer` or is declared in it, at any depth.
    [[nodiscard]] auto within(const ir_declaration& inner, const ir_declaration& outer) const -> bool;

private:
    std::unordered_map<symbol_id, const ir_declaration*> by_symbol_;
    std::unordered_map<const ir_declaration*, const ir_declaration*> parents_;
};

// Whether each alias is defined out of line, or none while it is being decided.
using alias_decisions = std::map<const ir_declaration*, std::optional<bool>>;

// Whether each type-scope object alias of `program` is defined out of line, by
// the declarations and bindings of `context`.
[[nodiscard]] auto decide_aliases(const ir_program& program, const lowering_context& context)
    -> alias_decisions;

// The `virtual`, `override` or `final` of the `this` parameter of `declaration`.
[[nodiscard]] auto this_specifier(const ir_declaration& declaration) -> virtual_specifier;

// A virtual function without a body is pure.
[[nodiscard]] auto is_pure_virtual(const ir_declaration& declaration) -> bool;

// A written virtual destructor without a body is pure, and defined after the
// type, since every derived destructor calls it; a generated one is empty.
[[nodiscard]] auto is_pure_virtual_destructor(const ir_declaration& declaration) -> bool;

// A member `operator==` or `operator<=>` without a body, other than a pure
// virtual one, is defaulted.
[[nodiscard]] auto is_defaulted_comparison(const ir_declaration& declaration) -> bool;

// Whether `declaration` is a copy or move function that a metafunction
// generates memberwise, which `= default` is, constexpr where it can be.
[[nodiscard]] auto is_defaulted_value_set(const ir_declaration& declaration) -> bool;

// An operator of a type without a `this` parameter, which Cpp1 takes only as a
// non-member.
[[nodiscard]] auto is_friend_operator(const ir_declaration& declaration) -> bool;

// A nested type of `type`, other than an alias.
[[nodiscard]] auto is_nested_type(const ir_declaration& member) -> bool;

// A data member of a type, other than a base.
[[nodiscard]] auto is_data_member(const ir_declaration& member) -> bool;

// The nested types of `type` that need it complete, as a base or a member held
// whole, directly or through another such nested type, that evaluate in
// their declarations a member function of a type in it, which `type` does not
// need them complete for, and those in `late`, by their bindings: each is
// declared in `type` and defined after it, following the others it needs.
[[nodiscard]] auto nested_types_defined_after(const ir_declaration& type, const lowering_context* context,
                                const std::set<const ir_declaration*>* late = nullptr)
    -> std::vector<const ir_declaration*>;

// Whether the result struct of the member function `function` names a type
// that is incomplete where the function is declared, also in a template
// argument, as `std::optional<T>` may need it complete: one of `types`, which
// enclose it, or a nested type defined after one of them. The struct is then
// declared in its type and defined after the outermost one.
[[nodiscard]] auto is_named_return_struct_defined_after(const ir_declaration& function,
                                          const enclosing_type* types,
                                          const lowering_context* context) -> bool;

// A namespace-scope object is declared `extern` in source order and defined
// after the function definitions, as upstream.
[[nodiscard]] auto is_deferred_object(const ir_declaration& declaration) -> bool;

// Whether a type member function is defined outside its type in `declaration`
// mode. A constexpr one is defined in its type, so that a constant after the
// type can evaluate it, unless it is in `placement.members_defined_late` or
// `placement.aliases_defined_early`, as is one in `placement.deduced_members_in_class`.
// One in `placement.members_in_constrained_class` is always defined in its type.
[[nodiscard]] auto is_defined_out_of_line(const ir_declaration& declaration,
                                          const declaration_placement& placement) -> bool;

// Whether the type-scope object alias `member` is declared in its type and
// defined after all type definitions (`decide_aliases`).
[[nodiscard]] auto is_alias_defined_out_of_line(const ir_declaration& member,
                                                const lowering_context* context) -> bool;

// The order in which the members of a type are declared in it.
struct class_member_order final {
    std::vector<const ir_declaration*> members;
    // The nested types that an earlier member's declaration names, or the
    // helper base of one of its own data members, which precedes it: each is
    // declared first, with its template parameter defaults.
    declaration_set declared_first;
};

// The members of `type`, each after the later ones that its in-class
// declaration needs before it. A data member needed brings the data members
// before it, which keep their order; it is not needed while one of those is
// being placed.
[[nodiscard]] auto order_class_members(const ir_declaration& type, const lowering_context* context)
    -> class_member_order;

// The members of `type` in order, but each alias defined out of line after
// the members its bindings name (by type and value) that are nested types or
// aliases defined out of line, whose own aliases it may use; a nested type
// follows those its aliases name.
[[nodiscard]] auto out_of_line_order(const ir_declaration& type, const lowering_context* context)
    -> std::vector<const ir_declaration*>;

}
