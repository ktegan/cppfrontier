#pragma once

#include <cppfrontier/pipeline.hpp>

#include "../scope_model.hpp"

#include <vector>

namespace cppfrontier::safety_detail {

auto check_comparisons(const ir_program& program, const scope_model& scopes,
                       std::vector<diagnostic>& diagnostics) -> void;

}  // namespace cppfrontier::safety_detail
