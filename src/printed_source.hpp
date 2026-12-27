#pragma once

#include <cppfrontier/ir.hpp>
#include <cppfrontier/source.hpp>

#include <string>

namespace cppfrontier {

// What `@print` prints of `declaration`: its source with the members that
// metafunctions generated for it and for the types nested in it, and the
// access and `virtual` that they gave its written members.
[[nodiscard]] auto printed_source(const source_text& source, const ir_declaration& declaration) -> std::string;

}
