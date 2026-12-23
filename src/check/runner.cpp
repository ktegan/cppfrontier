#include "runner.hpp"

#include "../ir_walk.hpp"

#include <algorithm>
#include <array>

namespace cppfrontier {

// The checks. Each is defined in its own file and listed once in `checks`.

// Type constraints `_ is C` whose `C` is not a concept: not a name, or a
// name that this translation unit declares as something else, which Clang
// reports only as a declaration specifier error; and template parameters of
// a type that a member of a base hides in Cpp1. Clang reports a concept's
// arguments. (constraint_checker.cpp)
auto check_constraints(const check_input& input, std::vector<diagnostic>& diagnostics) -> void;

// `this` in a function without a `this` parameter, or in a function
// expression in one, a name qualified by an object, `s::m`, and a member
// of a namespace named with `.`, `N.x`. (check/language_rules.cpp)
auto check_object_names(const check_input& input, std::vector<diagnostic>& diagnostics) -> void;

// With `-upstream-warnings`: code that upstream cppfront accepts too and
// gives another meaning. (check/upstream_meaning.cpp)
auto check_upstream_meaning(const check_input& input, std::vector<diagnostic>& diagnostics) -> void;

// Null initialization and assignment, arithmetic and bitwise operations on
// pointers. (check/pointer_checks.cpp)
auto check_pointer_safety(const check_input& input, std::vector<diagnostic>& diagnostics) -> void;

// Mixed-sign equality and `is` tests, literal conversions that narrow,
// division by zero, `is std::nullopt_t` on a `std::optional` and pointers
// compared with string literals. (check/operand_types.cpp)
auto check_operand_types(const check_input& input, std::vector<diagnostic>& diagnostics) -> void;

// Removes the `inspect_wildcard_message` error of
// each inspect whose coverage `check_inspect_exhaustiveness` decides.
// (inspect_patterns.cpp)
auto check_inspect_patterns(const check_input& input, std::vector<diagnostic>& diagnostics)
    -> void;

// An inspect without `is _` whose subject's type,
// in each instantiation, is not an `@adt` or `@enum` type (or, with `sealed`,
// a `@sealed` type) is `invalid-inspect`, and one whose unguarded
// alternatives do not name every case of it is `inspect-not-exhaustive`.
// (inspect_patterns.cpp)
auto check_inspect_exhaustiveness(const check_input& input, std::vector<diagnostic>& diagnostics)
    -> void;

// The `try-operator` experiment: `?` outside a function body statement that can
// return early, in a function with a deduced return type or named returns, or
// on the right of `&&` or `||`. Removes the `use-before-initialization` that
// the early return of a statement with such an error reports. (try_operator.cpp)
auto check_try_operator(const check_input& input, std::vector<diagnostic>& diagnostics) -> void;

// The `try-operator` experiment: `?` in a function whose declared return
// type, in an instantiation, is neither a `std::expected` nor a
// `std::optional`. (try_operator.cpp)
auto check_try_return_type(const check_input& input, std::vector<diagnostic>& diagnostics) -> void;

// The `exclusivity` experiment: an object passed `inout`, `out` or `move` to a
// function declared in the translated file while another argument of the
// same call mentions it or a part of it, with the passing of the function
// that Clang chose in each instantiation. (exclusivity.cpp)
auto check_exclusivity(const check_input& input, std::vector<diagnostic>& diagnostics) -> void;

// Unless `-no-use-after-move`: a use of a local or parameter after an
// explicit move, on every path (`use-after-move`) or some
// (`use-after-maybe-move`), and a move in a loop that the next iteration
// uses (`move-in-loop`), of a name whose type is not a scalar in an
// instantiation. With the `linear` experiment, also a value of a `@linear`
// type that a path does not consume (`linear-not-consumed`) or consumes twice
// (`linear-consumed-twice`), where a call consumes it when the function Clang
// chose takes it `copy`, `move` or `forward`. (use_after_move.cpp)
auto check_use_after_move(const check_input& input, std::vector<diagnostic>& diagnostics) -> void;

// Unless `-no-invalidated-view`: a use of a borrow after a non-const
// use or the end of the object whose data it refers into, on every path
// (`invalidated-view`) or some (`maybe-invalidated-view`), and a change to
// the range of an enclosing for loop (`range-invalidated`).
// (invalidated_view.cpp)
auto check_invalidated_view(const check_input& input, std::vector<diagnostic>& diagnostics) -> void;

// A temporary that a view, pointer or reference stored past its
// full-expression refers into: through a `[[clang::lifetimebound]]`
// parameter or a standard function that returns a reference or a view, or
// a view made of it. (check/dangling_views.cpp)
auto check_dangling_views(const check_input& input, std::vector<diagnostic>& diagnostics) -> void;

// A returned view of an object the function owns, `v[0]` of a local
// `std::vector<std::string>` returned as a `std::string_view`, where the
// type of the part is the compiler's. (check/dangling.cpp)
auto check_returned_views(const check_input& input, std::vector<diagnostic>& diagnostics) -> void;

// An ignored `std::expected`, and one returned where a function declared
// `throws(E)` returns a value. (typed_throws.cpp)
auto check_typed_throws(const check_input& input, std::vector<diagnostic>& diagnostics) -> void;

namespace {

constexpr auto checks = std::array{
    check{.name = "constraints", .phase = check_phase::pre_clang, .run = check_constraints},
    // A parameter list or base that recovery skipped may leave `this` undeclared.
    check{.name = "object-names", .phase = check_phase::pre_clang, .run = check_object_names,
          .after_errors = false},
    check{.name = "upstream-meaning", .phase = check_phase::pre_clang, .run = check_upstream_meaning},
    check{.name = "pointer-safety", .phase = check_phase::typed, .run = check_pointer_safety},
    check{.name = "operand-types", .phase = check_phase::typed, .run = check_operand_types},
    check{.name = "dangling-views", .phase = check_phase::typed, .run = check_dangling_views},
    check{.name = "returned-views", .phase = check_phase::typed, .run = check_returned_views},
    check{.name = "inspect-patterns", .phase = check_phase::pre_clang, .run = check_inspect_patterns},
    check{.name = "try-operator", .phase = check_phase::pre_clang,
          .experiment = experiment_id{"try-operator"}, .run = check_try_operator},
    check{.name = "inspect-exhaustiveness", .phase = check_phase::typed,
          .run = check_inspect_exhaustiveness},
    check{.name = "try-return-type", .phase = check_phase::typed,
          .experiment = experiment_id{"try-operator"}, .run = check_try_return_type},
    check{.name = "typed-throws", .phase = check_phase::typed,
          .experiment = experiment_id{"typed-throws"}, .run = check_typed_throws},
    check{.name = "exclusivity", .phase = check_phase::typed,
          .experiment = experiment_id{"exclusivity"}, .run = check_exclusivity},
    check{.name = "use-after-move", .phase = check_phase::typed, .run = check_use_after_move},
    check{.name = "invalidated-view", .phase = check_phase::typed, .run = check_invalidated_view},
};

}

auto registered_checks() -> std::span<const check> { return checks; }

namespace {

auto runs(const check& entry, check_phase phase, const translation_options& options) -> bool {
    return entry.phase == phase && (!entry.experiment || options.experiments.enabled(*entry.experiment));
}

}

auto has_checks(check_phase phase, const translation_options& options) -> bool {
    return std::ranges::any_of(checks, [&](const check& entry) { return runs(entry, phase, options); });
}

auto run_checks(check_phase phase, const check_input& input, std::vector<diagnostic>& diagnostics)
    -> void {
    for (const auto& entry : checks) {
        if (!runs(entry, phase, input.options)) continue;
        if (!entry.after_errors &&
            std::any_of(diagnostics.begin(), diagnostics.end(), [](const diagnostic& value) {
                return value.severity == diagnostic_severity::error;
            })) {
            continue;
        }
        entry.run(input, diagnostics);
    }
}

auto drop_restated(std::vector<diagnostic>& compiled, std::vector<diagnostic>& typed, const ir_program& program)
    -> void {
    // The functions that hold a typed error, by where they begin.
    auto functions = std::vector<source_span>{};
    if (!typed.empty()) {
        ir_detail::visit_declarations(program.declarations, [&](const ir_declaration& value) {
            if (value.kind == declaration_kind::function && !value.is_generated) functions.push_back(value.span);
        });
    }
    const auto in_copy = [&](const diagnostic& error, const diagnostic& value) {
        return value.severity == diagnostic_severity::error &&
            std::ranges::any_of(functions, [&](const source_span& function) {
                return function.begin == value.span.begin && function.begin <= error.span.begin &&
                    error.span.end <= function.end;
            });
    };
    const auto restates = [](std::string_view typed_code, std::string_view code) {
        if (typed_code == "mixed-sign-comparison") return code == typed_code;

        // Clang's -Wdangling: "object backing the pointer 'a' will be destroyed ...".
        if (typed_code == "dangling-view") return code == "compiler-warning";
        return typed_code == "narrowing-assignment" && (code == "narrowing-conversion" || code == "compiler-warning");
    };
    // Clang reports the early return of a `?` at the start of its operand,
    // "cannot return 'std::nullopt_t' from ...".
    const auto restates_try = [](const diagnostic& error, const diagnostic& value) {
        return error.code == "try-operator-return-type" && value.code == "return-conversion" &&
            value.span.begin.line == error.span.begin.line && value.span.begin <= error.span.begin &&
            (value.message.starts_with("cannot return 'std::nullopt_t'") ||
             value.message.starts_with("cannot return 'std::unexpected<"));
    };
    // Clang's -Wstring-compare and -Wdeprecated-array-compare, placed at the operator.
    const auto restates_comparison = [](const diagnostic& error, const diagnostic& value) {
        return error.code == "pointer-string-comparison" && value.code == "compiler-warning" &&
            value.span.begin.line == error.span.begin.line &&
            (value.message.starts_with("result of comparison against a string literal") ||
             value.message.starts_with("comparison between two arrays"));
    };
    // Clang's -Wunused-result.
    const auto restates_ignored = [](const diagnostic& error, const diagnostic& value) {
        return error.code == "typed-throws-ignored" && value.code == "compiler-warning" &&
            value.span.begin.line == error.span.begin.line &&
            value.message.starts_with("ignoring return value");
    };
    // Clang's -Wshift-count-*, also of a compound shift, -Wdivision-by-zero
    // and -Wcall-to-pure-virtual-from-ctor-dtor, placed at the operator or
    // the call, on the line of the translator's rule.
    const auto restates_undefined = [](const diagnostic& error, const diagnostic& value) {
        return (error.code == "shift-count" || error.code == "division-by-zero" ||
                error.code == "pure-virtual-call") &&
            (value.code == "undefined-behavior" ||
             (error.code == "shift-count" && value.code == "compiler-warning")) &&
            value.span.begin.line == error.span.begin.line;
    };
    std::erase_if(compiled, [&](const diagnostic& value) {
        return std::ranges::any_of(typed, [&](const diagnostic& error) {
            return error.severity == diagnostic_severity::error &&
                ((restates(error.code, value.code) &&
                  ((error.span.begin <= value.span.begin && value.span.begin <= error.span.end) ||
                   in_copy(error, value))) ||
                 restates_try(error, value) || restates_comparison(error, value) || restates_ignored(error, value) || restates_undefined(error, value));
        });
    });
    // Clang's -Wreturn-stack-address of a return that a typed check reports.
    std::erase_if(compiled, [&](const diagnostic& value) {
        return value.code == "owned-address-return" && std::ranges::any_of(typed, [&](const diagnostic& error) {
            return (error.code == "escaping-borrow" || error.code == "owned-address-return") &&
                error.severity == diagnostic_severity::error && error.span.begin <= value.span.begin &&
                value.span.begin <= error.span.end;
        });
    });
}

}
