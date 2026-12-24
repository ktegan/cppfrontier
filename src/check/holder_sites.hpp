#pragma once

#include <cppfrontier/pipeline.hpp>

#include "known_callees.hpp"

#include <vector>

namespace cppfrontier::safety_detail {

// The definite last uses (`flow::find_last_uses`), with the sites that
// `holder_sites` finds; `known_lvalue_callees` as for `analyze_safety`.
auto find_last_uses_with_holders(const ir_program& program, const scope_model& scopes,
                                 const known_callees& callees,
                                 bool known_lvalue_callees, initialization_plan& plan,
                                 std::vector<diagnostic>& diagnostics) -> void;

}  // namespace cppfrontier::safety_detail
