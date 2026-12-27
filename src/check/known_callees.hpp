#pragma once

#include "../known_types.hpp"
#include "../mentions.hpp"

namespace cppfrontier::safety_detail {

// The functions of the program, to find how a call passes an argument.
class known_callees final {
public:
    explicit known_callees(const known_types& types) : types_{types} {}

    [[nodiscard]] auto types() const -> const known_types& { return types_; }

    // The candidates of the call that `value` is a whole argument or the callee of.
    [[nodiscard]] auto candidates(const mention& value, scope_point point) const
        -> call_candidates {
        const auto* call = value.callee_of != nullptr ? value.callee_of : value.call;
        return call == nullptr ? call_candidates{} : types_.callees(*value.text, *call, point);
    }

private:
    const known_types& types_;
};

}  // namespace cppfrontier::safety_detail
