#pragma once

#include <cppfrontier/experiments.hpp>
#include <cppfrontier/ast.hpp>

#include <map>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <vector>

namespace cppfrontier {

class declaration_bindings;
class decisions;
class declaration_index;
class name_table;
struct ir_declaration;
struct ir_program;

// The runtime checks that the `-no-*-checks` flags leave on.
struct runtime_checks final {
    bool division_by_zero = true;
    bool subscripts = true;
    bool null_dereference = true;
    // `<`, `<=`, `>` and `>=` through `cpp2::impl::cmp_*`, which rejects mixed-sign integers.
    bool comparisons = true;
    // `-checked-arithmetic`: `+`, `-`, `*`, `/`, `%`, unary `-`,
    // their compound assignments, `++` and `--` through `cpp2::checked_*`,
    // which check integer operands.
    bool arithmetic = false;
};

// Experiment `lazy`: a lazy object, which every rendered expression reads
// through `.value()`. A name applies where lookup finds its symbol, or
// everywhere when the expression has no `point`.
struct lazy_object final {
    std::string name;
    symbol_id symbol = invalid_symbol;
};

// The configuration of lowering one program, which every expression and type
// rendered for it reads, in any position: a body, an initializer, a default
// argument or a signature. Lowering builds one; an `unsafe` block (experiment
// `unsafe`) renders with a copy whose checks are off. Without one, every
// check is on and no experiment is enabled.
struct lowering_context final {
    runtime_checks checks;
    experiment_set experiments;
    const std::vector<lazy_object>* lazy_objects = nullptr;
    // The name table, which text read where it knows its source position.
    const name_table* names = nullptr;
    // The binding table, which decides which UFCS calls call function objects.
    const declaration_bindings* bindings = nullptr;
    // With `translation_options::binding_shadow`, a line for each call whose
    // kind the renderer decides otherwise than the name table.
    std::vector<std::string>* call_shadow = nullptr;
    // `translation_options::decided`: the definite last uses passed without a move.
    const decisions* decided = nullptr;

    // Lowering's tables of the program, each set once it is built.
    // The declarations by symbol.
    const declaration_index* declarations = nullptr;
    // For each function expression, by name, the names in its source.
    const std::map<std::string, std::set<std::string>, std::less<>>* function_expression_names =
        nullptr;
    // Whether each type-scope object alias is defined out of line.
    const std::map<const ir_declaration*, std::optional<bool>>* alias_decisions = nullptr;
    // The class templates that a Cpp1 line declares a deduction guide for,
    // `box(T) -> box<T>;`.
    const std::set<std::string, std::less<>>* guided_types = nullptr;
    // The program as built, and the inline namespace of the named return
    // structs of its namespace functions; see `render_named_return_struct`.
    const ir_program* program = nullptr;
    std::string_view named_return_space;
    // `ir_declaration::this_object` of the function being rendered.
    std::string_view this_object;

    // This context without the runtime checks, as inside an `unsafe` block.
    [[nodiscard]] auto unchecked() const -> lowering_context {
        auto result = *this;
        result.checks = {false, false, false, false, false};
        return result;
    }
};

// `context`, or without one the default context.
[[nodiscard]] inline auto context_or_default(const lowering_context* context)
    -> const lowering_context& {
    static const auto none = lowering_context{};
    return context != nullptr ? *context : none;
}

}
