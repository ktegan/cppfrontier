#pragma once

// Definite initialization, a client of the forward analysis: a deferred
// local, `out` parameter or named return value is initialized on every path
// before it is read and before the function returns, in declaration order,
// once (no path from it reaches the next iteration of a loop that the local
// is declared outside of), by the first assignment `name = value` or `out`
// argument that every path through its statement evaluates. The first
// assignment of each deferred local constructs it (`initialization_plan`).

#include <cppfrontier/pipeline.hpp>

#include <cstddef>
#include <cstdint>
#include <optional>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include "dataflow.hpp"

namespace cppfrontier::flow {

enum class initialization_state : std::uint8_t {
    uninitialized,
    partial,
    initialized,
};

// A path's facts about the initialization of a local or parameter.
struct init_local final {
    enum mark : std::uint8_t {
        // A deferred local, not a named return value, not yet initialized,
        // which must be initialized in declaration order.
        ordered_mark = 1,
        not_initialized = 2,
        // A deferred local initialized on some path, not yet known to be
        // initialized on a path that left its scope.
        unmarked_leaving = 4,
        returned_mark = 8,
    };

    initialization_state initialization = initialization_state::uninitialized;
    source_span declaration;
    std::string name;
    bool deferred = false;
    bool reported = false;
    // An `out` argument that may not be evaluated was passed it uninitialized.
    bool conditional_out = false;
    // An `out` parameter or named return value, which every return must initialize.
    bool returned = false;
    bool named_return = false;
    // Initialized on a path that left the scope, as by `return`.
    bool initialized_before_leaving = false;
    // The last assignment or `out` argument that initialized it, on every path or some.
    source_span initialized_at;

    [[nodiscard]] auto marks() const -> std::uint8_t;
};

// How diagnostics name the local or parameter `entry`: a capture as `x$`.
[[nodiscard]] auto local_name(const scope_entry& entry) -> std::string;

// Whether the local or parameter `entry` is a named return value.
[[nodiscard]] auto is_named_return(const scope_entry& entry) -> bool;

class definite_init final {
public:
    using locals = local_map<init_local>;
    using paths = std::vector<path_locals<init_local>>;

    // The constructions go to `plan`.
    definite_init(initialization_plan& plan, const scope_model& scopes)
        : plan_{plan}, scopes_{scopes} {}

    // Declares the local or parameter `entry`.
    auto declare(locals& locals, const scope_entry& entry) const -> init_local&;
    // Makes `entry` deferred, not yet initialized, or initialized and not deferred.
    static auto set_deferred(locals& locals, const scope_entry* entry, bool deferred) -> void;

    // A path that throws, calls a function that does not return or stays in
    // an endless loop ends there, and needs no local initialized.
    static auto end_path(locals& locals) -> void;
    [[nodiscard]] static auto join(const locals& before, const paths& paths) -> locals;
    // A statement that began with `before` throws: an initialization it made
    // is undone, since an `out` argument's object is destroyed, and an
    // assignment constructs last.
    static auto restore(locals& thrown, const locals& before) -> void;

    // Analyzes the initializations and reads of `uses`, uses of `text`, which
    // `statement` evaluates at `point`. Outside an expression statement, only
    // `out` arguments initialize a deferred local.
    auto analyze(const statement& statement, const parsed_expression& text,
                 const local_uses& uses, locals& locals, std::vector<diagnostic>& diagnostics,
                 text_kind kind, scope_point point) -> void;
    // Initializes, in `when_true` and `when_false`, the deferred locals that
    // `condition`, evaluated from `entered`, with `uses`, passes as `out`
    // arguments evaluated whenever it is true or false, as in
    // `if ok && parse(out n) { use(n); }`.
    static auto initialize_on_outcome(const parsed_expression& condition, const local_uses& uses,
                                      const locals& entered, locals& when_true,
                                      locals& when_false) -> void;
    // An `if` that initializes a local on one branch but not the other. A
    // partial branch was already reported by the nested `if` that produced it.
    static auto check_branches(locals& before, const locals& first, const locals& second,
                               source_span span, std::vector<diagnostic>& diagnostics) -> void;
    // A loop entered with `before` reaches its next iteration with `next`,
    // which would initialize again the locals that this iteration did.
    static auto check_next_iteration(locals& before, const locals& next,
                                     std::vector<diagnostic>& diagnostics) -> void;
    // Reports and removes the locals of `inner` that a nested body declared
    // after `outer`; a path that `leaves` reports fewer.
    static auto close_scope(const locals& outer, locals& inner, bool leaves,
                            std::vector<diagnostic>& diagnostics) -> void;

    // The first read in `uses`, uses of `text`, of a text whose `out`
    // arguments may not be evaluated, such as a contract's.
    [[nodiscard]] static auto first_read(const std::vector<local_use>& uses,
                                         const parsed_expression& text, source_span fallback)
        -> std::optional<source_span>;
    // Reports a read at `at` of `entry` when it is a deferred local not yet
    // initialized; with `hint`, notes an `out` argument that may not have
    // initialized it.
    static auto report_read(locals& locals, const scope_entry* entry, source_span at, bool hint,
                            std::vector<diagnostic>& diagnostics) -> void;
    // An expression body, `text`, evaluated once, initializes the `out`
    // parameter `entry` if it assigns it or passes it as an `out` argument on
    // every path, with `uses`, and must not read it before.
    static auto analyze_expression_body(locals& locals, const scope_entry* entry,
                                        const std::vector<local_use>& uses,
                                        const parsed_expression& text, source_span fallback,
                                        std::vector<diagnostic>& diagnostics) -> void;

    // A path returns from the function at `at`, or with `end` falls off the
    // end of its body: `leaving` before the defers run, which may initialize
    // an `out` parameter, and `left` after. An `out` parameter or named
    // return value must be initialized, and with `end` so must every
    // deferred local.
    static auto leaving(locals& locals, source_span at, bool end,
                        std::vector<diagnostic>& diagnostics) -> void;
    static auto left(locals& locals, source_span at, bool end,
                     std::vector<diagnostic>& diagnostics) -> void;
    // Checks the locals where the body ends, which no path reaches unless
    // `reachable`.
    static auto report_uninitialized(const locals& locals, bool reachable,
                                     std::vector<diagnostic>& diagnostics) -> void;

private:
    initialization_plan& plan_;
    const scope_model& scopes_;
    // The assignments, by statement and target token, analyzed where their
    // deferred local was initialized.
    std::set<std::pair<statement_id, std::size_t>> assignments_;
};

}
