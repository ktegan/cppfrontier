#pragma once

// What the typed checks read of a translation unit: the declarations of its
// files, and the instantiations a declaration's code is bound in.

#include "../facts.hpp"
#include "check.hpp"

#include <algorithm>
#include <optional>
#include <utility>
#include <vector>

namespace cppfrontier {

// A Cpp2 declaration of a file of the unit: its node, in file 0 as that
// file's program has it, with that program and the facts of its checks.
struct unit_declaration final {
    const ir_program& program;
    const facts& types;
    cpp2_ref node;
};

// The Cpp2 declaration of `declaration`, in any file of `input.unit`, as a
// header's; without a unit, in the checked file.
[[nodiscard]] auto unit_declaration_of(const check_input& input, decl_ref declaration)
    -> std::optional<unit_declaration>;

// The diagnostics `check(context)` reports in each context of `entity`, each
// (position, code) once. A diagnostic first reported in an instantiation
// names it.
[[nodiscard]] auto for_each_instantiation(const facts& known, const cpp2_ref& entity, auto&& check)
    -> std::vector<diagnostic> {
    auto result = std::vector<diagnostic>{};
    for (const auto context : known.contexts(entity)) {
        for (auto&& value : check(context)) {
            const auto seen = std::any_of(result.begin(), result.end(), [&](const diagnostic& other) {
                return other.span.begin == value.span.begin && other.code == value.code;
            });
            if (seen) continue;
            if (context != pattern_context) {
                value.message += " (in `" + known.context_name(context) + "`)";
            }
            result.push_back(std::move(value));
        }
    }
    return result;
}

}
