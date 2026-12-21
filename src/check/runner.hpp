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
// narrowing error or warning on a narrowed literal. Removes from `typed` an
// `escaping-borrow` of a return that Clang's `owned-address-return` (its
// -Wreturn-stack-address) reports, which names the returned address as the
// translator's own check of that code does.
auto drop_restated(std::vector<diagnostic>& compiled, std::vector<diagnostic>& typed) -> void;

}
