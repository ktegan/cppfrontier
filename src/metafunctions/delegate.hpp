#pragma once

// The `delegate` experiment's `@delegate`.

#include <cppfrontier/pipeline.hpp>

#include "metafunction.hpp"



namespace cppfrontier::reflection_detail {

// `@delegate<member>` or `@delegate<member, f, g, ...>`: a forwarding function
// for every delegatable function of the type of the data member `member`, or
// for the named ones. A function the type already has is not forwarded; one
// that two `@delegate`s would forward is ambiguous.
auto apply_delegate(metafunction_context& context) -> void;

}
