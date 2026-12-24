#pragma once

// `@interface`, `@polymorphic_base` and `@sealed`.

#include <cppfrontier/pipeline.hpp>

#include "metafunction.hpp"

#include <vector>

namespace cppfrontier::reflection_detail {

// `@interface`: bases, public pure virtual functions only, a default
// constructor, protected copy and move, and a virtual destructor. With the
// experiment `interface-defaults`, a function with a body is virtual with
// that body as its default, and the default constructor is protected when no
// function is pure, so the type is still not instantiable.
auto apply_interface(metafunction_context& context) -> void;

// `@polymorphic_base`: no copy or move, and a destructor that is public and
// virtual (generated when missing) or protected and nonvirtual. A function
// without an access specifier is public, as upstream marks it.
auto apply_polymorphic_base(metafunction_context& context) -> void;

// `@sealed`: a `@polymorphic_base` or `@interface` whose derived types are all
// in this translation unit. The lowering is `seal_hierarchies`, once every type
// is reflected and the derived types are known.
auto apply_sealed(metafunction_context& context) -> void;

// The `@sealed` lowering: the base's constructors become private and each
// derived type a friend, so a type in another translation unit cannot
// construct its base.
auto seal_hierarchies(ir_program& program, std::vector<diagnostic>& diagnostics) -> void;

}
