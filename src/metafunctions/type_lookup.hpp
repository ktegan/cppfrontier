#pragma once

// The declaration a type written in a program names, before the scope model.

#include <cppfrontier/pipeline.hpp>

#include "metafunction.hpp"

#include <string_view>
#include <vector>

namespace cppfrontier::reflection_detail {

// Whether `value` names `type`, whose enclosing declaration is `parent`: as
// spelled, through a member alias of it, as `Self: type == T<U>;`, or
// qualified, as `N::T` or `::T`, or, in a template, `N::T<U>` with its own
// parameters, or, outside a template, through another alias.
[[nodiscard]] auto names_own_type(const ir_program& program, const ir_declaration& type,
                                  const ir_declaration* parent, const type_id& value) -> bool;

// Whether `declaration` inherits the constructors of a base, as
// `using B::operator=;` or `using B::B;`, and so declares no `B`.
[[nodiscard]] auto inherits_constructors(const ir_declaration& declaration) -> bool;

// What keeps a data member of type `type` from being assigned: `const`, or a
// type that is visibly a reference; empty when it can be.
[[nodiscard]] auto unassignable_kind(const type_id& type) -> std::string_view;

// `named`, written in `type`, with each alias of this translation unit that it
// names, `R: type == cpp1_ref<int>;`, which are among `aliases`, replaced by
// what the alias names, until a type that is no such alias or is visibly
// unassignable.
[[nodiscard]] auto without_aliases(const ir_program& program, const alias_names& aliases,
                                   const ir_declaration& type, type_id named) -> type_id;

// The same for a data member of `type`, also through the aliases of this
// translation unit that its type names.
[[nodiscard]] auto unassignable_kind(const ir_program& program, const alias_names& aliases,
                                     const ir_declaration& type, const ir_declaration& member)
    -> std::string_view;

// The declaration of the type named `type` as seen from `type_scope`, declared
// in `parent` (null at file scope): a nested type, one declared beside it, or
// one at file scope, also of an included header; a qualified name descends from
// where its first component is found. An alias names the type it aliases, as `score: type == score_t;`,
// a using-declaration the type it names, as `using lib::score;`, a namespace
// alias the namespace it names, and a using-directive brings the names of the
// namespace it names into the scope it is in, as an anonymous namespace brings
// its own. Null when no such type is declared in this translation unit.
// With `keep_alias`, the alias itself.
[[nodiscard]] auto find_type_declaration(const ir_program& program, const ir_declaration& type_scope,
                                         const ir_declaration* parent, const type_id& type, bool keep_alias = false)
    -> const ir_declaration*;

// The declarations from file scope to `target`, outermost first, or empty
// when `target` is not among `declarations` and their members.
[[nodiscard]] auto declaration_path(const std::vector<ir_declaration>& declarations,
                                    const ir_declaration& target) -> std::vector<const ir_declaration*>;

// The same among the file's declarations and then its included headers'.
[[nodiscard]] auto declaration_path(const ir_program& program, const ir_declaration& target)
    -> std::vector<const ir_declaration*>;

}
