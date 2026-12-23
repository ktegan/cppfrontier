#pragma once

#include "check.hpp"

#include <span>
#include <vector>

namespace cppfrontier {

// The registered checks, in the order they run.
[[nodiscard]] auto registered_checks() -> std::span<const check>;

// Whether `phase` has a check whose experiment `options` enables.
[[nodiscard]] auto has_checks(check_phase phase, const translation_options& options) -> bool;

// Runs the checks of `phase` whose experiment is enabled, in registry order.
auto run_checks(check_phase phase, const check_input& input, std::vector<diagnostic>& diagnostics)
    -> void;

// Removes from `compiled`, Clang's diagnostics, each one that restates a
// typed error at its place: the runtime's mixed-sign check, and Clang's
// narrowing error or warning on a narrowed literal, and Clang's
// `owned-address-return` (its -Wreturn-stack-address) of a return that an
// `escaping-borrow` reports; also an error in the function that a metafunction
// generates from the function of `program` that the typed error is in, which
// Clang places where that function begins.
auto drop_restated(std::vector<diagnostic>& compiled, std::vector<diagnostic>& typed, const ir_program& program)
    -> void;

}
