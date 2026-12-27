#pragma once

#include <cppfrontier/experiments.hpp>

namespace cppfrontier {

// The experimental syntax that a text may use. A text is parsed the same way
// wherever it is parsed, so each parse names its grammar, that of its program.
struct expression_grammar final {
    // `?` is a postfix operator (`try-operator`).
    bool try_operator = false;
    // `for` begins a for-comprehension (`comprehension`).
    bool comprehension = false;
    // `A | B` and `A & B` are type operators (`type-operators`). `|` binds
    // loosest, then `&`; `*` and `const` apply to one operand and a
    // parenthesized operand groups. A function type takes the whole range.
    bool type_operators = false;
};

[[nodiscard]] inline auto grammar_of(const experiment_set& experiments) -> expression_grammar {
    return {.try_operator = experiments.enabled("try-operator"),
            .comprehension = experiments.enabled("comprehension"),
            .type_operators = experiments.enabled("type-operators")};
}

}
