#pragma once

// Checks of a type's members once its metafunctions have run.

#include <cppfrontier/pipeline.hpp>

#include "metafunction.hpp"

#include <map>
#include <string>
#include <vector>

namespace cppfrontier::reflection_detail {

// A name a metafunction generated (in `generated_by`, with that metafunction)
// is reserved for it: another member may have the name only when both are
// functions, which overload, and the name does not begin with `_`, as the
// implementation's own names do. Generated functions overload each other, as
// the accessors of a `@union` alternative `_x` do.
auto check_generated_names(const ir_declaration& type,
                           const std::map<std::string, std::string, std::less<>>& generated_by,
                           std::vector<diagnostic>& diagnostics) -> void;

// A virtual member function of `type` has no ref-qualifier in Cpp1, which
// forbids one beside a ref-qualified function of the same name and
// parameter types, so a virtual function and one that is not cannot have
// the same Cpp1 parameter types other than `this` (`virtual-this-overload`,
// reported at the second).
auto check_virtual_overloads(const ir_program& program, const alias_names& aliases,
                             const ir_declaration& type, const ir_declaration* parent,
                             std::vector<diagnostic>& diagnostics)
    -> void;

// A member function of `type`, whose enclosing declaration is `parent`, that
// overrides a virtual function of a Cpp2 base, directly or through the base's
// bases, says so with `override` (`missing-override`), also one declared
// `virtual`. An `@interface`'s functions are virtual, also before it is
// reflected.
auto check_overrides(const ir_program& program, const alias_names& aliases,
                     const ir_declaration& type, const ir_declaration* parent,
                     std::vector<diagnostic>& diagnostics) -> void;

}
