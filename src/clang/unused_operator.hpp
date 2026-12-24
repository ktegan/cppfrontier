#pragma once

#include <cppfrontier/lowered.hpp>

namespace clang {
class Sema;
}

namespace cppfrontier {

// Reports, as a Clang warning, each operator of an `@impl<Trait, Type>`
// (experiment `trait`) that no expression calls, since an operator that `Type`
// has goes before it. One of an implementation that is a template is not
// reported: it may be called for some of its types.
auto report_unused_operators(clang::Sema& sema, const lowered_unit& lowered) -> void;

}
