#pragma once

#include <string>
#include <vector>

#include <cppfrontier/diagnostic.hpp>
#include <cppfrontier/experiments.hpp>
#include <cppfrontier/ir.hpp>

namespace cppfrontier {

// `@autodiff`: for each use of the metafunction, in program order, generates the
// derivative of each function of the type, and of the functions and types those
// functions use, as upstream's reflect.h2 does. The derivatives are Cpp2 text
// parsed into ordinary IR members, so reflection and lowering treat them like
// user declarations, parsed with the program's `experiments`.
auto apply_autodiff(ir_program& program, const experiment_set& experiments,
                    std::vector<diagnostic>& diagnostics) -> void;

// The runtime support headers, such as `"cpp2taylor.h"`, that the `@autodiff`
// uses in `declarations` need.
[[nodiscard]] auto autodiff_includes(const std::vector<ir_declaration>& declarations)
    -> std::vector<std::string>;

}
