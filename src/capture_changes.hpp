#pragma once

#include <cppfrontier/decisions.hpp>
#include <cppfrontier/ir.hpp>

#include <set>

#include "known_types.hpp"

namespace cppfrontier {

struct capture_lambdas final {
    // The function expressions with captures whose bodies change none of
    // them, so that their lambdas' call operators need not be `mutable`.
    std::set<symbol_id> unchanged;
    // Those of them whose bodies may change a capture only by a use whose
    // effect only a compile tells, assumed a read.
    std::set<symbol_id> assumed_const;
};

// Without `decided`, a use whose effect on a capture depends on the
// capture's type, as a call of a member on it, changes it; with it, the use
// reads it unless a decision round made its function expression `mutable`.
[[nodiscard]] auto unchanged_capture_lambdas(const ir_program& program, const known_types& types,
                                             const decisions* decided) -> capture_lambdas;

}
