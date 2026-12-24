#pragma once

// The metafunctions that say how a type is made, copied and moved.

#include <cppfrontier/pipeline.hpp>

#include "metafunction.hpp"



namespace cppfrontier::reflection_detail {

// `@singleton`: an object that only the generated `instance()` makes, and that
// is not copied or moved.
auto apply_singleton(metafunction_context& context) -> void;

// `@struct`: only public members, no virtual functions and no user-written
// `operator=`. Nothing is generated, so the Cpp1 struct is an aggregate with
// its implicit copy and move operations, initialized memberwise as `S x {a, b}`.
auto apply_struct(metafunction_context& context) -> void;

// `@copyable`: a missing `(out this, that)` constructor is generated and
// expanded by `generate_value_set`.
auto apply_copyable(metafunction_context& context) -> void;

// `@value`, `@basic_value`: `@copyable` with a public default constructor and
// destructor, and no protected or virtual functions.
auto apply_basic_value(metafunction_context& context) -> void;

// `@copy_constructible`: a missing copy constructor is generated, with the move
// constructor, but no assignment.
auto apply_copy_constructible(metafunction_context& context) -> void;

// `@cpp1_rule_of_zero`: no copy, move or destructor functions, and nothing
// generated, so Cpp1 provides the special member functions.
auto apply_cpp1_rule_of_zero(metafunction_context& context) -> void;

// `@linear`: a move-only type whose values a function must consume exactly
// once, which `analyze_safety` checks. A copy `operator=` is rejected; a
// missing move constructor or move assignment is generated memberwise, the
// copy functions are deleted, and a type that writes no constructor gets a
// defaulted default constructor, as a `@noncopyable` one does. The argument of
// `@linear<"message">` ends the report of a value that is not consumed.
auto apply_linear(metafunction_context& context) -> void;

// `@noncopyable`: no copy or move functions, and deleted copy functions, so a
// later metafunction cannot make the type copyable.
auto apply_noncopyable(metafunction_context& context) -> void;

// `@encapsulated`: no public data members.
auto apply_encapsulated(metafunction_context& context) -> void;

}
