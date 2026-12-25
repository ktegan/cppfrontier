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

    // Whether every candidate of the call that `value` is a whole argument
    // of, and at least one, takes it `inout`, other than as the `this` of a
    // virtual function, which has no ref-qualifier, and no unseen function may
    // be called. The callee `f` of `f()` passes the implicit `this` of a
    // member function.
    [[nodiscard]] static auto passes_inout(const mention& value,
                                           const call_candidates& candidates) -> bool {
        const auto inout = [&](const parameter& found) {
            return found.passing == passing_style::inout &&
                (found.name != "this" || found.this_specifier == virtual_specifier::none);
        };
        const auto argument = value.callee_of != nullptr ? 0 : value.argument;
        return !candidates.unseen_function &&
            (value.spread ? candidates.all_bind_spread(argument, inout)
                          : candidates.all_bind(argument, inout));
    }

    // Whether one of `candidates` returns a reference, through which the
    // value that the call leaves in an argument may be read.
    [[nodiscard]] static auto returns_reference(const call_candidates& candidates) -> bool {
        return std::ranges::any_of(candidates.functions, [](const ir_declaration* function) {
            const auto form = return_form_of(*function);
            return form == return_form::declared_forwarding || form == return_form::deduced_forwarding ||
                form == return_form::deduced_forwarding_ref;
        });
    }

    // Whether every candidate of the call that `value` is a whole argument
    // of, and at least one, takes it `move`, which binds only an rvalue, and
    // no unseen function may be called. The callee `f` of `f()` passes the
    // implicit `this` of a member function.
    [[nodiscard]] static auto passes_move(const mention& value,
                                          const call_candidates& candidates) -> bool {
        const auto move = [&](const parameter& found) {
            return found.passing == passing_style::move &&
                (found.name != "this" || found.this_specifier == virtual_specifier::none);
        };
        return (value.call != nullptr || value.callee_of != nullptr) && !value.spread &&
            !candidates.unseen_function && !candidates.cpp1_named &&
            candidates.all_bind(value.callee_of != nullptr ? 0 : value.argument, move);
    }

    // Whether a candidate of the call whose receiver is `value` takes it as
    // `inout this`, which an rvalue receiver would not call, and none as
    // `move this`, which it would: unless every candidate takes it `inout`,
    // which is `inout-last-use`, the receiver is not moved.
    [[nodiscard]] static auto may_take_inout_this(const mention& value,
                                                  const call_candidates& candidates) -> bool {
        const auto takes = [&](passing_style passing) {
            return candidates.any_binds(0, [&](const parameter& found) {
                return found.name == "this" && found.passing == passing;
            });
        };
        return (value.callee_of != nullptr || value.argument == 0) &&
            takes(passing_style::inout) && !takes(passing_style::move);
    }

private:
    const known_types& types_;
};

}  // namespace cppfrontier::safety_detail
