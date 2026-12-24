#pragma once

#include <cppfrontier/diagnostic.hpp>
#include <cppfrontier/ir.hpp>

#include <span>
#include <vector>

namespace cppfrontier {

// Reports the names that `program` declares and the translated code uses, with
// `checked_arithmetic` those of its helpers too.
auto check_declared_names(const ir_program& program, bool checked_arithmetic,
                          std::vector<diagnostic>& diagnostics) -> void;

// Reports the functions of `program`, after its metafunctions are applied,
// that break a rule on declarations. `declared`, sorted, are the functions
// the source declares that must have a body then, if they can.
auto check_reflected_declarations(const ir_program& program, std::span<const symbol_id> declared,
                                  std::vector<diagnostic>& diagnostics) -> void;

}
