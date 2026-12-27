#pragma once

#include <cppfrontier/lowered.hpp>

#include <clang/Sema/Sema.h>

// Reports, as an error, each object of a Cpp1 type `T` that `x: T = v` or
// `x: T = (v)` initializes on a Cpp2 line, in the translated file or a lowered
// `.h2` header, where Cpp1 rejects `T x = v;`: only an `explicit` constructor
// or conversion takes `v`, or `v` is the one element of a list or aggregate.
// `T(v)` names the type and may call an explicit constructor. A type written
// in Cpp2 says itself what `=` does.

namespace cppfrontier {

auto report_one_value_initializers(clang::Sema& sema, const lowered_unit& lowered) -> void;

}
