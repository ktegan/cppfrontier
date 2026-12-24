#pragma once

#include "check.hpp"

#include <span>
#include <vector>

namespace cppfrontier {

// The registered checks, in the order they run.
[[nodiscard]] auto registered_checks() -> std::span<const check>;

// Runs the checks of `phase` that `input.options` enables, in registry order.
auto run_checks(check_phase phase, const check_input& input, std::vector<diagnostic>& diagnostics)
    -> void;

}
