#include "definite_init.hpp"
#include "../diagnostic_codes.hpp"

#include <algorithm>
#include <functional>
#include <limits>
#include <map>
#include <string_view>

namespace cppfrontier::flow {
namespace {

// The codes that this file reports in several places.
constexpr auto initialization_in_loop_code = "initialization-in-loop";
constexpr auto initialization_order_code = "initialization-order";

// For the initialization of a deferred local: `name = value` assigns it when
// it is the first use other than an `out` argument, `out name` assigns it
// when an `out` argument is evaluated on every path, and any other use reads
// it, unless `out` arguments initialize it before (`outs_initialize_before`).
struct initialization_access final {
    bool assignment = false;
    bool out_argument = false;
    // An `out` argument that is evaluated on some paths only, and so does not initialize.
    bool conditional_out = false;
    // An assignment or `out` argument is in a for-comprehension's guard or value.
    bool repeated = false;
    bool read = false;
    // The token of the first assignment or `out` argument.
    std::size_t position = std::numeric_limits<std::size_t>::max();
    // The token of the assignment's target, when `assignment`.
    std::size_t assigned = std::numeric_limits<std::size_t>::max();
    // The token of the first read, and where it is when `read_position` does not say.
    std::size_t read_position = std::numeric_limits<std::size_t>::max();
    const local_use* read_use = nullptr;

    auto read_at(std::size_t token, const local_use* use = nullptr) -> void {
        if (!read || token < read_position) {
            read_position = token;
            read_use = use;
        }
        read = true;
    }
    [[nodiscard]] auto read_span() const -> std::optional<source_span> {
        return read_use != nullptr ? read_use->where() : std::nullopt;
    }
};

auto initialization_access_of(const std::vector<local_use>& uses, const expression_text& text)
    -> initialization_access {
    auto result = initialization_access{};
    auto outs = std::vector<const local_use*>{};
    for (const auto& use : uses) {
        if (use.role == mention_role::out) outs.push_back(&use);
    }
    for (const auto& use : uses) {
        if (use.repeated &&
            (use.role == mention_role::assigned || use.role == mention_role::out)) {
            result.repeated = true;
        }
        if (use.role == mention_role::assigned && !result.assignment && !result.read) {
            result.assignment = true;
            result.assigned = use.token;
            result.position = std::min(result.position, use.token);
        }
        else if (use.role == mention_role::out) {
            result.position = std::min(result.position, use.token);
        }
        else if (!outs_initialize_before(text, outs, use.token)) {
            result.read_at(use.token, &use);
        }
    }
    result.out_argument = evaluates_out(text, text.root, outs, std::nullopt);
    result.conditional_out = !outs.empty() && !result.out_argument;
    return result;
}

auto report_once(init_local& state, std::vector<diagnostic>& diagnostics,
                 std::string_view code, source_span span, std::string message) -> void {
    if (state.reported) return;
    diagnostics.push_back({std::string{code}, diagnostic_severity::error, span,
                           std::move(message)});
    state.reported = true;
}

// The note on a diagnostic about `local` not being initialized, for an `out`
// argument that may not have initialized it.
auto out_hint(const init_local& local) -> std::string {
    return local.conditional_out
        ? " (an 'out' argument after '&&' or '||' or in one inspect alternative may not be "
          "evaluated, and does not initialize it)"
        : "";
}

// How a diagnostic names a local, an `out` parameter or a named return value.
auto described(const init_local& local) -> std::string {
    return (local.named_return ? "named return value "
            : local.returned   ? "out parameter "
                               : "local variable ") + local.name;
}

auto merge_initialization(initialization_state first, initialization_state second)
    -> initialization_state {
    if (first == initialization_state::initialized &&
        second == initialization_state::initialized) {
        return initialization_state::initialized;
    }
    if (first == initialization_state::uninitialized &&
        second == initialization_state::uninitialized) {
        return initialization_state::uninitialized;
    }
    return initialization_state::partial;
}

// A deferred local that is not yet initialized.
auto is_pending(const init_local& local) -> bool {
    return local.deferred && local.initialization != initialization_state::initialized;
}

// Whether `local`, the local of `entry`, is the declaration its name finds at `point`.
auto names(const scope_model& scopes, const scope_entry* entry, const init_local& local,
           scope_point point) -> bool {
    return scopes.lookup(local.name, point) == entry;
}

auto before(const source_position& left, const source_position& right) -> bool {
    return left.line != right.line ? left.line < right.line : left.column < right.column;
}

// A local is checked where its scope ends; where every path left before
// (`reachable` is false), one that some path initialized is not reported,
// since a path that leaves never joins the others.
auto report_uninitialized(const init_local& local, std::vector<diagnostic>& diagnostics,
                          bool reachable = true) -> void {
    if (!local.deferred || local.initialization == initialization_state::initialized ||
        local.reported) {
        return;
    }
    if (!reachable && !local.returned &&
        (local.initialization != initialization_state::uninitialized ||
         local.initialized_before_leaving)) {
        return;
    }
    diagnostics.push_back({
        use_before_initialization_code, diagnostic_severity::error, local.declaration,
        described(local) +
            (local.initialization == initialization_state::partial ||
                     local.initialized_before_leaving
                ? " must be initialized on every path" : " is never initialized") +
            out_hint(local)});
}

// Reports the `out` parameters, or with `named_returns` the named return
// values, not yet initialized where a path returns at `at`, or with `end`
// where it falls off the end of the body.
auto report_pending(definite_init::locals& locals, source_span at, bool end, bool named_returns,
                    std::vector<diagnostic>& diagnostics) -> void {
    for (const auto* entry : locals.marked(init_local::returned_mark)) {
        const auto& found = locals.at(entry);
        if (found.named_return != named_returns || !is_pending(found)) continue;
        auto& local = locals.edit(entry);
        if (end) report_uninitialized(local, diagnostics);
        else report_once(local, diagnostics, use_before_initialization_code, at,
                         local.name + " must be initialized before 'return'" +
                             out_hint(local));
        local.reported = true;
    }
}

}

auto init_local::marks() const -> std::uint8_t {
    auto result = std::uint8_t{0};
    const auto initialized = initialization == initialization_state::initialized;
    if (deferred && !named_return && !initialized) result |= ordered_mark;
    if (!initialized) result |= not_initialized;
    if (deferred && initialization != initialization_state::uninitialized &&
        !initialized_before_leaving) {
        result |= unmarked_leaving;
    }
    if (returned) result |= returned_mark;
    return result;
}

auto local_name(const scope_entry& entry) -> std::string {
    return entry.declared_capture != nullptr ? entry.declared_capture->expression.source() + "$"
                                             : entry.name;
}

auto is_named_return(const scope_entry& entry) -> bool {
    const auto* form = entry.declaring_statement != nullptr
        ? std::get_if<statement::declaration_form>(&entry.declaring_statement->form) : nullptr;
    return form != nullptr && form->declaration && form->declaration->is_named_return;
}

auto definite_init::declare(locals& locals, const scope_entry& entry) const -> init_local& {
    const auto* parameter = entry.declared_parameter;
    const auto* form = entry.declaring_statement != nullptr
        ? std::get_if<statement::declaration_form>(&entry.declaring_statement->form) : nullptr;
    const auto* declaration = form != nullptr && form->declaration ? &*form->declaration : nullptr;
    // A statement parameter has an initializer.
    const auto initialized = parameter != nullptr
        ? parameter->passing != passing_style::out ||
            entry.kind == scope_model::entry_kind::statement_parameter
        : declaration == nullptr || !declaration->initializer.empty();
    auto& local = locals.insert(scopes_, entry);
    local.declaration = entry.span;
    local.name = local_name(entry);
    local.initialization = initialized ? initialization_state::initialized
                                       : initialization_state::uninitialized;
    local.deferred = !initialized;
    local.named_return = is_named_return(entry);
    local.returned = local.named_return || (parameter != nullptr && !initialized);
    return local;
}

auto definite_init::set_deferred(locals& locals, const scope_entry* entry, bool deferred) -> void {
    auto& local = locals.edit(entry);
    local.initialization = deferred ? initialization_state::uninitialized
                                    : initialization_state::initialized;
    local.deferred = deferred;
}

auto definite_init::end_path(locals& locals) -> void {
    for (const auto* entry : locals.marked(init_local::not_initialized)) {
        locals.edit(entry).initialization = initialization_state::initialized;
    }
}

// A local reported on any path is not reported again, and one initialized
// before leaving on any path is so after them.
auto definite_init::join(const locals& before, const paths& paths) -> locals {
    auto joined = join_locals(before, paths,
        [](init_local& local, const init_local& found, join_run run) {
            local.reported = local.reported || found.reported;
            local.initialized_before_leaving = local.initialized_before_leaving ||
                found.initialized_before_leaving ||
                (run.leaves && found.initialization != initialization_state::uninitialized);
            if (!run.reaches) return;
            if (run.first) {
                local.initialization = found.initialization;
                local.conditional_out = found.conditional_out;
                local.initialized_at = found.initialized_at;
            }
            else {
                if (local.initialization == initialization_state::uninitialized) {
                    local.initialized_at = found.initialized_at;
                }
                local.initialization = merge_initialization(local.initialization,
                                                            found.initialization);
                local.conditional_out = local.conditional_out || found.conditional_out;
            }
        });
    // Only a deferred local's initialization before leaving is reported. A
    // local that every path leaves as it was is initialized before leaving
    // if a path leaves.
    if (std::any_of(paths.begin(), paths.end(), [](const auto& path) { return path.leaves; })) {
        for (const auto* entry : before.marked(init_local::unmarked_leaving)) {
            if (!std::ranges::binary_search(joined.changed, entry, std::less<>{})) {
                joined.locals.edit(entry).initialized_before_leaving = true;
            }
        }
    }
    return std::move(joined.locals);
}

auto definite_init::restore(locals& thrown, const locals& before) -> void {
    // A local the statement leaves as it was is restored as it is.
    for (const auto* entry : locals::differences(thrown, before)) {
        const auto* found = before.find(entry);
        if (found == nullptr || !thrown.contains(entry)) continue;
        auto& local = thrown.edit(entry);
        local.initialization = found->initialization;
        local.conditional_out = found->conditional_out;
    }
}

auto definite_init::analyze(const statement& statement, const parsed_expression& text,
                            const local_uses& uses, locals& locals,
                            std::vector<diagnostic>& diagnostics, text_kind kind,
                            scope_point point) -> void {
    const auto constructs = kind == text_kind::statement;
    const auto condition = kind == text_kind::condition;
    auto initialized = std::vector<init_local*>{};
    auto initialized_entries = std::vector<const scope_entry*>{};
    auto positions = std::vector<std::size_t>{};
    for (const auto& [entry, local_uses] : uses) {
        auto& local = locals.edit(entry);
        const auto at = [&](std::size_t token) { return token_span(text, token, statement.span); };
        // An assignment that constructs `local` on some paths only.
        const auto report_mixed = [&](std::size_t token) {
            report_once(local, diagnostics, use_before_initialization_code, at(token),
                described(local) + " cannot be initialized here, where it is "
                    "initialized on some paths only");
        };
        // A defer body is analyzed on each path that leaves its block, and an
        // assignment in it constructs on all of them or none.
        if (!is_pending(local)) {
            if (local.deferred && constructs) {
                const auto access = initialization_access_of(local_uses, text.tree());
                if (access.assignment &&
                    assignments_.insert({statement.id, access.assigned}).second) {
                    const auto& constructions = plan_.constructions[statement.id];
                    if (std::any_of(constructions.begin(), constructions.end(),
                                    [&](const construction& value) {
                                        return value.position == access.assigned;
                                    })) {
                        report_mixed(access.assigned);
                    }
                }
            }
            continue;
        }
        auto access = initialization_access_of(local_uses, text.tree());
        // An assignment's right operand is evaluated first, so an `out`
        // argument there initializes the local that the assignment assigns.
        if (access.assignment && (access.out_argument || access.conditional_out)) {
            access.assignment = false;
            if (!access.out_argument) report_mixed(access.assigned);
        }
        // Initializing a local that is initialized on some paths only reads it.
        const auto reinitialized = local.initialization == initialization_state::partial &&
            !local.conditional_out && (access.assignment || access.out_argument) &&
            access.position <= access.read_position;
        if ((!constructs || local.initialization == initialization_state::partial) &&
            access.assignment) {
            access.assignment = false;
            access.read_at(access.assigned);
        }
        if (local.initialization == initialization_state::partial && access.out_argument) {
            access.out_argument = false;
            access.read_at(access.position);
        }
        const auto read_at = access.read_span().value_or(at(access.read_position));
        if (access.repeated && local.initialization != initialization_state::initialized &&
            (access.assignment || access.out_argument || access.conditional_out)) {
            report_once(local, diagnostics, initialization_in_loop_code, at(access.position),
                described(local) + " cannot be initialized inside a comprehension, whose guard "
                "and value are evaluated once per element");
        }
        else if (access.assignment || access.out_argument) {
            if (local.initialization == initialization_state::uninitialized) {
                initialized.push_back(&local);
                initialized_entries.push_back(entry);
                positions.push_back(access.position);
                // A statement analyzed again, in a loop or a defer body, constructs once.
                auto& constructions = plan_.constructions[statement.id];
                if (access.assignment &&
                    assignments_.contains({statement.id, access.assigned})) {
                    report_mixed(access.assigned);
                }
                if (access.assignment &&
                    std::none_of(constructions.begin(), constructions.end(),
                                 [&](const construction& value) {
                                     return value.position == access.assigned;
                                 })) {
                    constructions.push_back({access.assigned, local.name});
                }
            }
        }
        if (access.read && reinitialized) {
            report_once(local, diagnostics, use_before_initialization_code,
                read_at, described(local) +
                    " cannot be initialized here, where it is initialized on some paths only");
        }
        else if (access.read) {
            report_once(local, diagnostics, use_before_initialization_code,
                read_at, described(local) + " is used " +
                    (condition ? "in a condition " : "") + "before it was initialized" +
                    out_hint(local));
        }
        else if (access.conditional_out && !access.assignment && !access.out_argument) {
            if (local.initialization == initialization_state::uninitialized) {
                local.initialized_at = at(access.position);
                local.initialization = initialization_state::partial;
                local.conditional_out = true;
            }
        }
    }
    // The deferred locals of one block are initialized in declaration order,
    // which their destruction reverses, and so are `out` parameters, which the
    // caller owns; named return values are not ordered.
    const auto ordered_together = [](const scope_entry& first_entry, const init_local& first,
                                     const scope_entry& second_entry, const init_local& second) {
        return !first.named_return && !second.named_return && first.returned == second.returned &&
            first_entry.scope == second_entry.scope;
    };
    for (auto index = std::size_t{0}; index < initialized.size(); ++index) {
        const auto* later = initialized[index];
        for (const auto* entry : locals.ordered_before(later->declaration.begin)) {
            auto& local = locals.edit(entry);
            if (std::find(initialized.begin(), initialized.end(), &local) != initialized.end() ||
                !ordered_together(*entry, local, *initialized_entries[index], *later) ||
                !names(scopes_, entry, local, point)) {
                continue;
            }
            report_once(local, diagnostics, initialization_order_code,
                token_span(text, positions[index], statement.span),
                described(local) + " must be initialized before " + later->name +
                " (local variables must be initialized in the order they are declared)");
        }
    }
    // Locals initialized by one statement are initialized in the order of
    // evaluation, taken as left to right where it is unsequenced.
    const auto initialized_before = [&](std::size_t first, std::size_t second) {
        return evaluated_before(text.tree(), first, second) ||
            (first < second && !evaluated_before(text.tree(), second, first));
    };
    for (auto later = std::size_t{0}; later < initialized.size(); ++later) {
        for (auto earlier = std::size_t{0}; earlier < initialized.size(); ++earlier) {
            if (!ordered_together(*initialized_entries[earlier], *initialized[earlier],
                                  *initialized_entries[later], *initialized[later]) ||
                !before(initialized[earlier]->declaration.begin,
                        initialized[later]->declaration.begin) ||
                initialized_before(positions[earlier], positions[later])) {
                continue;
            }
            report_once(*initialized[earlier], diagnostics, initialization_order_code,
                token_span(text, positions[later], statement.span),
                described(*initialized[earlier]) +
                " must be initialized before " + initialized[later]->name +
                " (local variables must be initialized in the order they are declared)");
        }
    }
    for (auto index = std::size_t{0}; index < initialized.size(); ++index) {
        initialized[index]->initialization = initialization_state::initialized;
        initialized[index]->initialized_at = token_span(text, positions[index], statement.span);
    }
}

auto definite_init::initialize_on_outcome(const parsed_expression& condition,
                                         const local_uses& uses, const locals& entered,
                                         locals& when_true, locals& when_false) -> void {
    for (const auto& [entry, local_uses] : uses) {
        const auto& local = when_true.at(entry);
        if (entered.at(entry).initialization != initialization_state::uninitialized ||
            local.initialization != initialization_state::partial || !local.conditional_out ||
            local.reported) {
            continue;
        }
        auto outs = std::vector<const local_use*>{};
        for (const auto& use : local_uses) {
            if (use.role == mention_role::out) outs.push_back(&use);
        }
        for (auto [state, outcome] : {std::pair{&when_true, true}, {&when_false, false}}) {
            if (evaluates_out(condition.tree(), condition.tree().root, outs, outcome)) {
                auto& initialized = state->edit(entry);
                initialized.initialization = initialization_state::initialized;
                initialized.conditional_out = false;
            }
        }
    }
}

auto definite_init::check_branches(locals& before, const locals& first, const locals& second,
                                   source_span span, std::vector<diagnostic>& diagnostics)
    -> void {
    // A local that neither branch changes is merged as it was.
    auto changed = locals::differences(before, first);
    const auto second_changed = locals::differences(before, second);
    changed.insert(changed.end(), second_changed.begin(), second_changed.end());
    std::ranges::sort(changed, std::less<>{});
    changed.erase(std::unique(changed.begin(), changed.end()), changed.end());
    for (const auto* symbol : changed) {
        const auto* first_state = first.find(symbol);
        const auto* second_state = second.find(symbol);
        if (!before.contains(symbol) || first_state == nullptr || second_state == nullptr) {
            continue;
        }
        const auto merged = merge_initialization(
            first_state->initialization, second_state->initialization);
        const auto& local = before.at(symbol);
        if (merged == initialization_state::partial &&
            local.initialization != initialization_state::partial &&
            first_state->initialization != initialization_state::partial &&
            second_state->initialization != initialization_state::partial) {
            diagnostics.push_back({
                "initialization-branch-mismatch", diagnostic_severity::error, local.declaration,
                described(local) + " must be initialized on both branches or neither branch - "
                    "the \"if\" on line " + std::to_string(span.begin.line) +
                    " initializes it on one branch but not the other"});
            before.edit(symbol).reported = true;
        }
    }
}

auto definite_init::check_next_iteration(locals& before, const locals& next,
                                         std::vector<diagnostic>& diagnostics) -> void {
    for (const auto* entry : locals::differences(before, next)) {
        const auto* found = next.find(entry);
        if (found == nullptr || found->reported || !before.contains(entry) ||
            found->initialization == initialization_state::uninitialized ||
            before.at(entry).initialization != initialization_state::uninitialized) {
            continue;
        }
        report_once(before.edit(entry), diagnostics, initialization_in_loop_code, found->initialized_at,
            described(*found) + " cannot be initialized here, where the loop's next iteration would initialize it "
                "again - leave the loop after it, as by 'break', or initialize it before the loop");
    }
}

auto definite_init::close_scope(const locals& outer, locals& inner, bool leaves,
                                std::vector<diagnostic>& diagnostics) -> void {
    for (const auto* entry : locals::differences(outer, inner)) {
        const auto* local = inner.find(entry);
        if (local == nullptr || outer.contains(entry)) continue;
        flow::report_uninitialized(*local, diagnostics, !leaves);
        inner.erase(entry);
    }
}

auto definite_init::first_read(const std::vector<local_use>& uses, const parsed_expression& text,
                               source_span fallback) -> std::optional<source_span> {
    const auto access = initialization_access_of(uses, text.tree());
    if (!access.read) return std::nullopt;
    return access.read_span().value_or(token_span(text, access.read_position, fallback));
}

auto definite_init::report_read(locals& locals, const scope_entry* entry, source_span at,
                                bool hint, std::vector<diagnostic>& diagnostics) -> void {
    if (!is_pending(locals.at(entry))) return;
    auto& local = locals.edit(entry);
    report_once(local, diagnostics, use_before_initialization_code, at,
                described(local) + " is used before it was initialized" +
                    (hint ? out_hint(local) : std::string{}));
}

auto definite_init::analyze_expression_body(locals& locals, const scope_entry* entry,
                                            const std::vector<local_use>& uses,
                                            const parsed_expression& text, source_span fallback,
                                            std::vector<diagnostic>& diagnostics) -> void {
    if (!is_pending(locals.at(entry))) return;
    auto& local = locals.edit(entry);
    const auto access = initialization_access_of(uses, text.tree());
    if (access.read) {
        report_once(local, diagnostics, use_before_initialization_code,
                    access.read_span().value_or(
                        token_span(text, access.read_position, fallback)),
                    described(local) + " is used before it was initialized" + out_hint(local));
    }
    else if (access.assignment || access.out_argument) {
        local.initialization = initialization_state::initialized;
    }
    else if (access.conditional_out) {
        local.initialization = initialization_state::partial;
        local.conditional_out = true;
    }
}

auto definite_init::leaving(locals& locals, source_span at, bool end,
                            std::vector<diagnostic>& diagnostics) -> void {
    report_pending(locals, at, end, true, diagnostics);
    // A deferred local is checked where the body ends, if a path reaches it.
    if (end) {
        for (const auto* entry : locals.marked(init_local::ordered_mark)) {
            if (locals.at(entry).returned) continue;
            auto& local = locals.edit(entry);
            flow::report_uninitialized(local, diagnostics);
            local.reported = true;
        }
    }
}

auto definite_init::left(locals& locals, source_span at, bool end,
                         std::vector<diagnostic>& diagnostics) -> void {
    report_pending(locals, at, end, false, diagnostics);
}

auto definite_init::report_uninitialized(const locals& locals, bool reachable,
                                         std::vector<diagnostic>& diagnostics) -> void {
    locals.for_each([&](const scope_entry*, const init_local& local) {
        flow::report_uninitialized(local, diagnostics, reachable);
    });
}

}
