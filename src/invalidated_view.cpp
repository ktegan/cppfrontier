#include "check/dangling.hpp"
#include "check/loan.hpp"
#include "diagnostic_codes.hpp"
#include "expression_queries.hpp"
#include "flow/definite_init.hpp"
#include "flow/cfg.hpp"
#include "check/typed_detail.hpp"
#include "check/typed_entities.hpp"
#include "copied_last_use.hpp"
#include "facts.hpp"
#include "interpolation.hpp"
#include "name_spelling.hpp"
#include "no_return.hpp"
#include "operators.hpp"
#include "source_nodes.hpp"

#include <cctype>

// The `invalidated-view` check: a flow analysis of each function body,
// in each instantiation, that follows what each borrow, a value that refers
// into another object's storage, depends on, and reports a use of one after
// a non-const use of the object whose data it refers into, or the end of
// that object's scope, and a change to the range of an enclosing for loop.

namespace cppfrontier::safety_detail {

namespace {

// The codes that this file reports in several places.
constexpr auto invalidated_view_code = "invalidated-view";
constexpr auto owned_borrow_code = "owned-borrow";
constexpr auto range_invalidated_code = "range-invalidated";
constexpr auto view_capture_code = "view-capture";

using typed_detail::declared_node;
using typed_detail::library;
using typed_detail::operands;
using typed_detail::spelled;
using typed_detail::token_at;

// The object that `this` names, as a loan's root.
const auto this_object = scope_model::entry{};
// A namespace-scope or static object that a Cpp1 body stores into, as a
// loan's root; its path begins with the object's name.
const auto global_object = scope_model::entry{};

// The depth of a change `end` makes by a write that changes no structure.
constexpr auto written = std::uint8_t{0xFF};

// What ended a borrow: the statement text `site` at `at` that changed or
// moved its owner `owner`, or the end of the owner's scope.
struct ending final {
    source_span at;
    std::string site;
    std::string owner;
    bool moved = false;
    bool scope = false;
    // A change through the borrows of `owner`, of what they refer into.
    bool referred = false;
    // Why a call is assumed to make the change, when no body known here makes it.
    std::string assumed;
    // A call that took ownership of what the pointer `owner` points to and ended its lifetime.
    bool freed = false;
    // Every loan it ended was only assumed kept (`loan::kept`), one by a
    // call's result (`loan::returned`) or by what a call may store (`loan::stored`).
    bool kept = false;
    bool returned = false;
    bool stored = false;
    // Every loan it ended is one of what a coroutine's frame reads (`loan::frame`).
    bool frame = false;
    // It ended some of the loans of a borrow that may refer into others, which it may refer into instead.
    bool partly = false;

    // Assumed rather than shown by a rule or a body, which makes a report a warning.
    [[nodiscard]] auto severity() const -> diagnostic_severity {
        return assumed.empty() && !kept ? diagnostic_severity::error : diagnostic_severity::warning;
    }
};

// Why a borrow is only assumed kept (`loan::kept`), and how to make it shown.
constexpr auto kept_reason = std::string_view{
    ": the constructor that made it is not known here, stores elsewhere than into its object, or makes a class "
    "not marked 'gsl::Pointer' - define the constructor where it is seen, take that parameter by value if it "
    "does not keep it, or mark the class 'gsl::Pointer' if it does"};

// Why a borrow is only assumed stored (`loan::stored`), and how to make it shown.
constexpr auto stored_reason = std::string_view{
    ": a call that runs no body known here may store a borrow of what it takes by reference or pointer into "
    "what it may change - define the function where it is seen, or mark it 'cpp2::stores(\"none\")' or what "
    "it stores 'clang::lifetime_capture_by', or give it a borrow rule"};

// `why`, assumed for `reason`.
auto assumed(const std::shared_ptr<const ending>& why, std::string_view reason) -> std::shared_ptr<const ending> {
    auto found = *why;
    found.assumed = reason;
    return std::make_shared<const ending>(std::move(found));
}

// What the message of a borrow's or a loop's ending `ended` of the borrow
// or range `name` adds: what to do.
auto hint(const ending& ended, std::string_view name) -> std::string {
    if (ended.kept) {
        auto shown = ended;
        shown.kept = false;
        if (ended.returned) {
            return hint(shown, name) + "; " + std::string{name} + " is only assumed to refer into " + ended.owner + ": " +
                std::string{assumed_origin};
        }
        if (ended.stored) {
            return hint(shown, name) + "; " + std::string{name} + " is only assumed to hold a borrow of " + ended.owner +
                std::string{stored_reason};
        }
        return hint(shown, name) + "; " + std::string{name} + " is only assumed to keep " + ended.owner +
            std::string{kept_reason};
    }
    if (!ended.assumed.empty()) {
        return " - " + ended.assumed + ", so it is assumed to change " + ended.owner +
            "; if it does not, mark it 'gsl::lifetime_const' or give it a borrow rule";
    }
    if (ended.scope) return " - declare " + ended.owner + " in a scope that holds the use of " + std::string{name};
    if (ended.freed) return " - give " + std::string{name} + " a new value before this use";
    if (ended.frame) {
        return " - the coroutine that made " + std::string{name} + " reads " + ended.owner +
            " when it runs: take that parameter by value, or do not change " + ended.owner + " while " +
            std::string{name} + " lives";
    }
    if (ended.moved) return " - copy what " + std::string{name} + " refers to before the move";
    return " - take " + std::string{name} + " again after the change, or copy what it refers to before it";
}

// The first of `values` that `matches`, one not only assumed kept if there is one.
template <typename Matches>
auto first_shown(const loans& values, Matches matches) -> loans::const_iterator {
    const auto shown = std::ranges::find_if(values, [&](const loan& value) { return !value.kept && matches(value); });
    return shown != values.end() ? shown : std::ranges::find_if(values, matches);
}

// What a report of the loan `value` adds when it is only assumed kept, and its severity.
auto kept_hint(const loan& value) -> std::string {
    if (!value.kept) return "";
    if (value.returned) return "; it is only assumed to refer into it: " + std::string{assumed_origin};
    if (value.stored) return "; it is only assumed to hold this borrow" + std::string{stored_reason};
    return std::string{"; it is only assumed to keep what it was made from"} + std::string{kept_reason};
}
auto severity_of(const loan& value) -> diagnostic_severity {
    return value.kept ? diagnostic_severity::warning : diagnostic_severity::error;
}

enum class validity : std::uint8_t { valid, maybe, invalid };

// Whether a path's ending `found`, of a borrow in state `state` there, is
// reported at a join rather than `kept`: the first one, or one shown by a
// rule or a body over an assumed one.
auto shown_over(const std::shared_ptr<const ending>& kept, const std::shared_ptr<const ending>& found, validity state)
    -> bool {
    if (!kept) return true;
    return found && state != validity::valid && kept->severity() == diagnostic_severity::warning &&
        found->severity() == diagnostic_severity::error;
}

// The name an operand's text begins with, `pp` of `pp**`.
auto leading_name(std::string_view text) -> std::string_view {
    const auto end = std::ranges::find_if_not(text, [](char c) { return std::isalnum(static_cast<unsigned char>(c)) || c == '_'; });
    return text.substr(0, static_cast<std::size_t>(end - text.begin()));
}

auto merged(validity left, validity right) -> validity { return left == right ? left : validity::maybe; }

// A path's facts about a local: what a borrow depends on and whether that
// is still valid, and for the parameter of a range for loop, the range.
struct view_local final {
    enum mark : std::uint8_t {
        tracked = 1,
        ranged = 2,
        // Ended by the previous iteration of a loop.
        carried_end = 4,
    };
    static constexpr std::uint8_t ordered_mark = 0;

    source_span declaration;
    std::string name;
    // A borrow, whose `held` loans are what its value refers into; a holder,
    // an object with borrows among its parts, as a container of views, whose
    // `held` loans are what they refer into; or a reference, whose `held`
    // loans are the objects it binds and `to` what their values refer into.
    bool borrow = false;
    bool holder = false;
    bool reference = false;
    loans held;
    loans to;
    validity state = validity::valid;
    std::shared_ptr<const ending> ended;
    // While a loop is analyzed again, the ending that reached this iteration from the previous one.
    std::shared_ptr<const ending> carried;
    // The loans of the iteration of a range for loop, and their state.
    loans range;
    std::string range_name;
    validity range_state = validity::valid;
    std::shared_ptr<const ending> range_ended;

    [[nodiscard]] auto marks() const -> std::uint8_t {
        auto result = std::uint8_t{0};
        if (borrow || holder || reference) result |= tracked;
        if (!range.empty()) result |= ranged;
        if (carried) result |= carried_end;
        return result;
    }
};

using view_map = flow::local_map<view_local>;

// A store at `at` of a borrow `value` of an object that ends with the
// function into `part`, which outlives it (`escaping-store`).
struct escape final {
    loan part;
    loan value;
    source_span at;

    auto operator==(const escape&) const -> bool = default;
};

struct view_facts final {
    view_map locals;
    // The stores of a path that nothing has taken away since.
    std::vector<escape> escapes;
    copied_last_uses::pending copies;
};

struct view_function_data final {};

using view_context = flow::walk_context<view_facts, view_function_data>;

// What a Cpp2 function does to the borrows of its arguments, in loans of
// its parameters (`this_object` for its object): the objects whose
// contents it may invalidate and what its result may refer into. Unknown
// for a function that may run other code: virtual, recursive, or without
// a body.
struct summary final {
    bool known = false;
    loans invalidated;
    // Those a change its body makes invalidates, not only an assumed one.
    loans certain;
    // Those a change may end the lifetimes in, not only move or point elsewhere.
    loans lifetimes;
    // Those a change invalidates the addresses in, not only iterators.
    loans addresses;
    referents result;
    // The borrows it stores into the parts of its object or parameters:
    // each part stored into, and what the stored values refer into.
    std::vector<std::pair<loan, loans>> stored;
    // The root of each parameter, in order.
    std::vector<const scope_model::entry*> parameters;
    // A function expression's, and the root of each of its captures, in order.
    const function_expression* expression = nullptr;
    std::vector<const scope_model::entry*> captures;
    // Whether the last parameter is a pack, which takes the remaining arguments.
    bool pack = false;
    // `active`: being made, for a function called by itself: what the rounds
    // before found. `stale`: made from that of an active one, for the next round.
    enum class stage : std::uint8_t { made, active, stale };
    stage state = stage::stale;
    // The number of active summaries when it became active, or that of the
    // first of the active ones it is made from.
    static constexpr auto none = std::numeric_limits<std::size_t>::max();
    std::size_t order = none;
};

class view_analysis;

// What a check run reads, and the summaries it has made.
struct view_inputs final {
    const check_input& input;
    const name_table& names;
    std::map<std::pair<const ir_declaration*, context_id>, summary> summaries;
    std::map<cpp2_ref, const ir_declaration*> functions;
    // The namespace-scope and static objects declared in Cpp1 or named with `::`.
    std::map<decl_ref, scope_model::entry> globals;
    // Recursive functions are summarized together, in rounds that start from
    // summaries that say nothing, until one adds nothing: the active
    // summaries, the lowest `summary::order` of one called since the
    // innermost started, the summaries made from an active one, and whether
    // one has more than in the round before.
    std::size_t active = 0;
    std::size_t lowest = summary::none;
    std::vector<summary*> provisional;
    bool grew = false;
};

// Whether `next` has a loan that `before` has not, or only assumes.
auto grows(const loans& before, const loans& next) -> bool {
    return std::ranges::any_of(next, [&](const loan& value) {
        const auto found = std::ranges::find(before, value);
        return found == before.end() || (found->kept && !value.kept);
    });
}

auto grows(const summary& before, const summary& next) -> bool {
    return grows(before.invalidated, next.invalidated) || grows(before.certain, next.certain) ||
        grows(before.lifetimes, next.lifetimes) || grows(before.addresses, next.addresses) ||
        grows(before.result.in, next.result.in) || grows(before.result.to, next.result.to) ||
        std::ranges::any_of(next.stored, [&](const auto& each) {
            const auto found = std::ranges::find(before.stored, each.first, &std::pair<loan, loans>::first);
            return found == before.stored.end() || grows(found->second, each.second);
        });
}

// Whether a call passes an argument to a parameter that may change it.
auto changes(passing value) -> bool { return value == passing::inout || value == passing::out || value == passing::move; }

class view_analysis final {
public:
    using facts = view_facts;
    using function_data = view_function_data;
    using walk = flow::forward_analysis<view_analysis>;
    using path = flow::path_state<view_facts>;

    view_analysis(view_inputs& inputs, context_id context, summary* summarizing)
        : in_{inputs}, scopes_{inputs.input.scopes}, code_{*inputs.input.types, context}, summary_{summarizing},
          copies_{inputs.names, scopes_, code_, inputs.input.program.function_expressions},
          escaping_store_{inputs.input.options.check_escaping_store},
          view_captures_{inputs.input.options.view_capture_warnings} {}

    auto join(const facts& before, const std::vector<const path*>& paths) const -> facts {
        auto locals = std::vector<flow::path_locals<view_local>>{};
        for (const auto* path : paths) locals.push_back({&path->facts.locals, path->leaves});
        // A store that some path reaching the join keeps.
        auto escapes = std::vector<escape>{};
        auto copies = copied_last_uses::pending{};
        const auto all_leave = std::ranges::all_of(paths, [](const path* each) { return each->leaves; });
        for (const auto* path : paths) {
            if (path->leaves && !all_leave) continue;
            for (const auto& each : path->facts.escapes) {
                if (std::ranges::find(escapes, each) == escapes.end()) escapes.push_back(each);
            }
            copied_last_uses::join(copies, path->facts.copies);
        }
        return {flow::join_locals(before.locals, locals, [](view_local& local, const view_local& found, flow::join_run run) {
            if (!run.reaches) return;
            if (run.first) {
                local.held = found.held;
                local.to = found.to;
                local.state = found.state;
                local.ended = found.ended;
                local.carried = found.carried;
                local.range_state = found.range_state;
                local.range_ended = found.range_ended;
                return;
            }
            add(local.held, found.held);
            add(local.to, found.to);
            local.state = merged(local.state, found.state);
            if (shown_over(local.ended, found.ended, found.state)) local.ended = found.ended;
            if (!local.carried) local.carried = found.carried;
            local.range_state = merged(local.range_state, found.range_state);
            if (shown_over(local.range_ended, found.range_ended, found.range_state)) local.range_ended = found.range_ended;
        }).locals, std::move(escapes), std::move(copies)};
    }

    // Declares `entry`: a borrow or a reference is followed, from what its
    // initializer, just evaluated, refers into; the parameter of a range
    // for loop also follows the loop's range.
    auto declare(facts& facts, const scope_model::entry& entry, int) -> void {
        auto& local = facts.locals.insert(scopes_, entry);
        if (const auto found = bound_.find(&entry); found != bound_.end()) {
            local = found->second;
            initializer_.reset();
            return;
        }
        local.declaration = entry.span;
        local.name = flow::local_name(entry);
        const auto type = code_.declared_type(entry);
        if (!type || code_.info(*type).dependent) return;
        local.reference = code_.info(*type).reference;
        local.borrow = !local.reference && borrow(*type);
        local.holder = !local.reference && !local.borrow && code_.info(*type).may_refer;
        const auto bound_refers = local.reference && code_.info(*type).pointee && code_.info(*code_.info(*type).pointee).may_refer;
        const auto initialized = std::exchange(initializer_, std::nullopt);
        if (const auto* range = range_of(entry)) {
            local.range = owned(range->contents, true);
            local.range_name = range->name;
            if (local.reference) local.held = owned(range->contents, false);
            if (local.borrow) local.held = range->refers;
            if (bound_refers) local.to = range->refers;
            return;
        }
        // A parameter's value refers into what its argument's does, and a
        // capture's into what its expression's did.
        const auto parameter = entry.declared_parameter != nullptr && entry.kind == scope_model::entry_kind::parameter;
        if (parameter || entry.declared_capture != nullptr) {
            const auto referent = loan{&entry, "", 0, false, 1};
            if (local.borrow || local.holder) local.held = {referent};
            if (bound_refers) local.to = {referent};
            return;
        }
        const auto callee = initialized ? code_.callee_at(declared_node(entry)) : std::nullopt;
        // The result of a coroutine, or a copy of one, holds what it keeps in its frame.
        if (initialized && !local.reference && !local.borrow && initialized->node != nullptr &&
            frame_of(*initialized->text, *initialized->node, initialized->value)) {
            local.holder = true;
            local.held = outliving(initialized->value.to, initialized->statement, *initialized->context);
            return;
        }
        if (initialized && (local.borrow || local.reference || local.holder)) {
            local.held = local.reference ? initialized->value.in : holds(facts, *type, *initialized, callee);
            if (bound_refers) local.to = initialized->value.to;
            // A reference to a borrow or holder that its initializer makes is that object.
            if (bound_refers && initialized->text != nullptr && initialized->node != nullptr) {
                const auto from = type_of_value(*initialized);
                const auto view = borrow(*code_.info(*type).pointee);
                if ((view && from && owner(*from)) || closure(*initialized->text, *initialized->node) ||
                    code_.category_of(*initialized->text, ungrouped(initialized->text->tokens, *initialized->node)) ==
                        value_category::prvalue) {
                    local.reference = false;
                    local.borrow = view;
                    local.holder = !view;
                    local.held = holds(facts, *code_.info(*type).pointee, *initialized, callee);
                    local.to.clear();
                }
            }
            const auto extends = local.reference && initialized->node != nullptr && extended(*initialized->text, *initialized->node);
            if (entry.declared_parameter != nullptr && entry.declared_parameter->passing != passing_style::copy &&
                initialized->node != nullptr && !is_list(*initialized->text, *initialized->node)) {
                const auto roots = roots_of(initialized->text->tokens, *initialized->node);
                local.held = without(local.held, roots);
                local.to = without(local.to, roots);
            }
            local.held = extends ? lasting(local.held) : outliving(local.held, initialized->statement, *initialized->context);
            local.to = outliving(local.to, initialized->statement, *initialized->context);
        }
        // The pointers a constructor takes ownership of, the owner now `entry`.
        if (initialized && initialized->context != nullptr && callee && callee->constructor) {
            take_ownership(*callee, *initialized->text, items_of(*initialized->text, *initialized->node),
                           initialized->items, {{loan{&entry, "", 0}}}, facts, *initialized->context,
                           initialized->point, initialized->statement, false);
            auto state = path{};
            state.facts = std::move(facts);
            auto reader = reading{state, *initialized->context, initialized->point, initialized->statement};
            const auto object = referents{{loan{&entry, "", 0}}, {}};
            store_in_globals(*callee, *initialized->text, nullptr, &object,
                             items_of(*initialized->text, *initialized->node), initialized->items, reader);
            facts = std::move(state.facts);
        }
    }

    auto evaluate(walk&, const statement& statement, const parsed_expression& text, path& state,
                  const view_context& context, int, flow::text_kind kind, scope_point point) -> void {
        tested_ = bindings_of(statement, text);
        evaluate_text(statement, text, state, context, kind, point);
        read_copies(text, state.facts, point, false);
        // The bindings of a condition are declared again for its body.
        for (const auto& binding : std::exchange(tested_, {})) {
            const auto* entry = scopes_.declared_by(binding);
            const auto* local = entry != nullptr ? state.facts.locals.find(entry) : nullptr;
            if (local == nullptr) continue;
            bound_.insert_or_assign(entry, *local);
            state.facts.locals.erase(entry);
        }
    }

    auto evaluate_text(const statement& statement, const parsed_expression& text, path& state,
                       const view_context& context, flow::text_kind kind, scope_point point) -> void {
        initializer_.reset();
        list_items_.clear();
        if (text.empty()) {
            check_range(statement, text, state, context);
            return;
        }
        const auto& tree = text.tree();
        const auto* whole = typed_detail::whole(tree);
        auto reader = reading{state, context, point, statement.span, false};
        if (whole == nullptr) {
            for (const auto& child : tree.root.children) {
                const auto value = read(tree, child, reader);
                // A throw outside every `try` block of the function leaves it, as a return does; one
                // inside a `try` block leaves the locals declared there before a handler runs.
                if (tree.root.children.size() == 1 && tree.tokens.front().text == "throw") {
                    report_returned(tree, child, value, reader, "thrown",
                                    context.throws != nullptr ? std::optional{context.try_statement} : std::nullopt);
                }
            }
            return;
        }
        auto items = std::vector<referents>{};
        auto value = read_list(tree, *whole, reader, items);
        if (std::holds_alternative<statement::destructuring_form>(statement.form)) {
            const auto names = declared_names(statement);
            for (std::size_t index = 0; index < names.size(); ++index) {
                auto local = element_local(*names[index], items.size() == names.size() ? items[index] : value);
                local.held = outliving(local.held, statement.span, context);
                bound_.insert_or_assign(names[index], std::move(local));
            }
        }
        const auto* loop = std::get_if<statement::loop_form>(&statement.form);
        if (statement.kind == statement_kind::for_statement && loop != nullptr && &text == &loop->condition) {
            // A coroutine's frame reads what it keeps while the loop iterates it.
            auto iterated = contents(tree, *whole, value);
            if (frame_of(tree, *whole, value)) add(iterated, value.to);
            ranges_[&statement] = {lasting(iterated), spelled(tree, *whole), lasting(elements_refer(tree, *whole, value))};
        }
        if (statement.kind == statement_kind::return_statement) {
            report_returned(tree, *whole, value, reader);
            report_returned_reference(tree, *whole, value, reader);
            if (summary_ != nullptr) returned(tree, *whole, value, state.facts);
        }
        if (kind == flow::text_kind::initializer || kind == flow::text_kind::binding) {
            initializer_ = initialized{std::move(value), &tree, whole, std::move(items), &context, point, statement.span};
        }
        check_range(statement, text, state, context);
    }

    // A contract may not be evaluated.
    auto contract(walk&, const statement& statement, const std::vector<const parsed_expression*>& texts, path& state,
                  const view_context& context) -> void {
        const auto point = scopes_.at(statement);
        for (const auto* text : texts) {
            if (text->empty()) continue;
            auto reader = reading{state, context, point, statement.span, true};
            for (const auto& child : text->tree().root.children) read(text->tree(), child, reader);
            read_copies(*text, state.facts, point, true);
        }
    }

    static auto outcomes(const statement&, const parsed_expression&, const facts&, facts&, facts&,
                         const view_context&) -> void {}
    static auto branches(facts&, const facts&, const facts&, source_span, const view_context&) -> void {}

    // The borrows of the locals leaving their scope end, the last declared first.
    auto close_scope(const facts& outer, facts& inner, bool, const view_context& context) -> void {
        auto leaving = std::vector<const scope_model::entry*>{};
        for (const auto* entry : view_map::differences(outer.locals, inner.locals)) {
            if (!outer.locals.contains(entry) && inner.locals.contains(entry)) leaving.push_back(entry);
        }
        std::ranges::sort(leaving, [](const auto* first, const auto* second) { return second->span.begin < first->span.begin; });
        for (const auto* entry : leaving) {
            const auto& local = inner.locals.at(entry);
            // What runs in it until now uses what it refers into.
            if (runs(local) && local.state != validity::valid && local.ended) {
                report_use(entry, local, local.ended->at, context, ", which runs until it is joined or ends,");
            }
            // The destructor of a holder may read what it refers into.
            if (local.holder) {
                for (const auto& value : local.held) copies_.read(*value.root, inner.copies);
            }
            take_escapes(inner, *entry);
            end(inner, {loan{entry, "", 0}}, 0, false, false,
                std::make_shared<const ending>(ending{local.declaration, "", local.name, false, true}));
            inner.locals.erase(entry);
        }
    }

    auto end_locals(const facts& outer, facts& inner, const view_context& context) -> void {
        close_scope(outer, inner, false, context);
    }

    [[nodiscard]] static auto runs(const view_local& local) -> bool {
        return !local.reference && std::ranges::any_of(local.held, &loan::running);
    }

    // What the locals that the objects `parts` are in run no longer uses what it refers into.
    static auto finish(facts& facts, const loans& parts) -> void {
        for (const auto& part : parts) {
            const auto* local = part.referent == 0 ? facts.locals.find(part.root) : nullptr;
            if (local == nullptr || !runs(*local)) continue;
            auto& changed = facts.locals.edit(part.root);
            std::erase_if(changed.held, &loan::running);
            changed.state = validity::valid;
            changed.ended.reset();
            changed.carried.reset();
        }
    }

    static auto end_path(facts&) -> void {}

    // The borrows ended since `before` are possibly ended.
    static auto restore(facts& thrown, const facts& before) -> void {
        for (const auto* entry : view_map::differences(thrown.locals, before.locals)) {
            const auto* found = before.locals.find(entry);
            if (found == nullptr || !thrown.locals.contains(entry)) continue;
            auto& local = thrown.locals.edit(entry);
            local.state = merged(local.state, found->state);
            add(local.held, found->held);
            local.range_state = merged(local.range_state, found->range_state);
        }
        copied_last_uses::join(thrown.copies, before.copies);
    }

    // A borrow ended in an iteration reaches the next, where a second pass finds its uses.
    auto carry(const facts& before, facts& next, const view_context&) const -> bool {
        // The next iteration may read a local declared outside the loop.
        auto carries = std::ranges::any_of(next.copies, [&](std::size_t argument) {
            return before.locals.contains(copies_.declared_by(argument)) &&
                !std::ranges::binary_search(before.copies, argument);
        });
        for (const auto* entry : view_map::differences(before.locals, next.locals)) {
            const auto* entered = before.locals.find(entry);
            if (entered == nullptr) continue;
            const auto& local = next.locals.at(entry);
            if (local.state != validity::valid && local.ended &&
                (entered->state == validity::valid || entered->ended != local.ended)) {
                next.locals.edit(entry).carried = local.ended;
                carries = true;
            }
        }
        return carries;
    }

    static auto leave_loop(facts& path, const facts& before) -> void {
        auto carried = path.locals.marked(view_local::carried_end);
        const auto entered = before.locals.marked(view_local::carried_end);
        carried.insert(carried.end(), entered.begin(), entered.end());
        for (const auto* entry : carried) {
            if (path.locals.contains(entry) && before.locals.contains(entry)) {
                path.locals.edit(entry).carried = before.locals.at(entry).carried;
            }
        }
    }

    static auto jump(const facts&, int, const view_context&) -> void {}
    static auto leaving(facts&, source_span, flow::function_exit, const view_context&) -> void {}
    // The function's locals end. A borrow stored into what outlives it and
    // still there escapes.
    auto left(facts& facts, source_span, flow::function_exit, const scope_model::entry*, const view_context& context) -> void {
        const auto held = facts.locals.marked(view_local::tracked);
        if (std::ranges::any_of(held, [&](const auto* entry) { return runs(facts.locals.at(entry)); })) {
            auto ended = facts;
            close_scope({}, ended, true, context);
        }
        for (const auto* entry : view_map::differences({}, facts.locals)) take_escapes(facts, *entry);
        if (summary_ != nullptr) {
            for (const auto& each : facts.escapes) add_stored(each.part, {each.value});
            return;
        }
        for (const auto& each : facts.escapes) {
            if (each.value.view != nullptr && !ends_with_function(each.value, facts)) {
                report_view_captures({each.value}, facts, each.at, context);
                continue;
            }
            const auto& name = each.value.root->name;
            if (!first_report(each.value.root, each.at, escaping_borrow_code, context)) continue;
            context.diagnostics->push_back({escaping_borrow_code, severity_of(each.value), each.at,
                "this stores a borrow of " + name + " in " + place_name(each.part) + ", which outlives the function, while " +
                    name + " ends with it - store a copy of what it refers to" + capture_hint(each.value) +
                    kept_hint(each.value)});
        }
    }

    auto stops(const parsed_expression& text, scope_point point) const -> bool {
        static const auto declared = std::set<std::string, std::less<>>{};
        return calls_no_return(text.tree(), declared, [&](std::string name) -> std::optional<std::string> {
            const auto* found = scopes_.lookup(name, point);
            if (found != nullptr && scopes_.resolve(*found)->kind != scope_model::entry_kind::using_name) {
                return std::nullopt;
            }
            return scopes_.without_namespace_aliases(std::move(name), point);
        });
    }

    static auto returned_name(const parsed_expression&, scope_point) -> const scope_model::entry* { return nullptr; }

    // The analyses before Clang (src/safety.cpp) report these.
    static auto let_else_completes(source_span, const view_context&) -> void {}
    static auto body_completes(source_span, const view_context&) -> void {}

    // An expression body is evaluated once, as `return body;` is.
    auto analyze_expression_body(walk& walk, const ir_declaration& declaration, path& state,
                                 const view_context& context) -> void {
        const auto point = scopes_.inside(declaration.symbol);
        const auto& text = declaration.body;
        const auto& tree = text.tree();
        if (const auto* whole = typed_detail::whole(tree)) {
            auto reader = reading{state, context, point, declaration.span, false};
            const auto value = read(tree, *whole, reader);
            if (summary_ != nullptr) returned(tree, *whole, value, state.facts);
            report_returned(tree, *whole, value, reader);
            report_returned_reference(tree, *whole, value, reader);
        }
        read_copies(text, state.facts, point, false);
        walk.leave_function(state, declaration.span, context, flow::function_exit::end);
    }

    // Reports the arguments that the function copies at their last use.
    auto report_copies(std::vector<diagnostic>& diagnostics) const -> void { copies_.report(diagnostics); }

private:
    view_inputs& in_;
    const scope_model& scopes_;
    typed_detail::code_facts code_;
    summary* summary_;
    copied_last_uses copies_;
    bool escaping_store_ = false;
    bool view_captures_ = false;
    // Rounds after which recursive functions are left unknown.
    static constexpr auto rounds_limit = 8;
    // The function analyzed, for its result's form in a summary.
    const ir_declaration* function_ = nullptr;
    std::set<std::tuple<const scope_model::entry*, std::uint32_t, std::uint32_t, std::string_view>> reported_;

    // The range of each range for loop, by its statement: what the
    // iteration and its parameter refer into, how it is written, and what
    // the values of its elements refer into.
    struct range_value final {
        loans contents;
        std::string name;
        loans refers;
    };
    std::map<const statement*, range_value> ranges_;
    // What each capture of the function expressions made here refers into, by name.
    std::map<std::string, std::vector<loans>, std::less<>> closures_;

    // A temporary that a statement makes, which ends with it.
    struct temporary final {
        const expression_text* text = nullptr;
        const expression* node = nullptr;
        type_ref type{};
        // Others may share what it owns.
        bool shares = false;
        // Made from `node` to pass it.
        bool made = false;
    };
    // The temporaries made here, by the root of their loans, which is kept
    // for each expression and for what is made from it to pass it.
    std::map<const scope_model::entry*, temporary> temporaries_;
    std::map<std::pair<const expression*, bool>, scope_model::entry> temporary_roots_;

    // The values of the items of each list `(a, b)` of the text being read.
    std::map<const expression*, std::vector<referents>> list_items_;

    // The value of the initializer just evaluated, for the declaration it initializes.
    struct initialized final {
        referents value;
        const expression_text* text = nullptr;
        const expression* node = nullptr;
        // The values of a list `(a, b)`'s items, or the single value's.
        std::vector<referents> items;
        // Where it was evaluated, for a report about the declaration.
        const view_context* context = nullptr;
        scope_point point;
        source_span statement;
    };
    std::optional<initialized> initializer_;
    // The bindings of the condition being evaluated.
    std::span<const statement::binding> tested_;
    // The locals that a condition or a destructuring binds, as evaluating it leaves them.
    std::map<const scope_model::entry*, view_local> bound_;

    // How an operand is read: wholly, or only for a part of it that is not
    // a borrow, `h.count`, or for a call whose result borrows nothing and
    // that reads nothing past a borrow the holder holds, `views.size()`.
    enum class use : std::uint8_t { whole, field, call };

    // The state of reading one text.
    struct reading final {
        path& state;
        const view_context& context;
        scope_point point;
        source_span statement;
        // Inside an operand that may not be evaluated, as a `&&`'s second.
        bool conditional = false;
        // The target of the assignment being read, whose old borrows are not used.
        const expression* assigned = nullptr;
        // How the next operand read is used.
        use part = use::whole;
        // The next operand read names an object for a member, a subscript, a
        // member call, `&` or `++`, rather than accessing it.
        bool naming = false;
    };

public:
    auto set_function(const ir_declaration& function) -> void {
        function_ = &function;
        copies_.follow(function);
    }

    // Reads the initializer of `declaration`, an object declared outside functions.
    auto initialize(const ir_declaration& declaration, path& state, const view_context& context) -> void {
        const auto node = declaration_node(declaration);
        auto type = code_.type_at(node);
        if (!type) type = code_.type_at(name_node(declaration.span.begin, declaration.name));
        const auto& tree = declaration.body.tree();
        const auto* whole = typed_detail::whole(tree);
        if (!type || whole == nullptr) return;
        auto reader = reading{state, context, scopes_.inside(declaration.symbol), declaration.span, false};
        auto items = std::vector<referents>{};
        const auto value = read_list(tree, *whole, reader, items);
        if (!code_.info(*type).reference) {
            outliving(holds(state.facts, *type, initialized{value, &tree, whole, items}, code_.callee_at(node)),
                      declaration.span, context);
        }
        else if (!extended(tree, *whole)) outliving(value.in, declaration.span, context);
    }

    // Declares the parameters of `function` other than `this`, without the
    // unnamed `_` ones with `named`, and a function expression's captures.
    auto declare_inputs(const ir_declaration& function, facts& facts, bool named) -> void {
        for (const auto& parameter : function.parameters) {
            const auto* entry = scopes_.declared_as(parameter);
            if (entry != nullptr && !is_this_parameter(parameter) && !(named && parameter.name == "_")) {
                declare(facts, *entry, 0);
            }
        }
        if (const auto* expression = find_function_expression(in_.input.program.function_expressions, function.name)) {
            for (const auto& capture : expression->captures) {
                if (const auto* entry = scopes_.declared_as(capture)) declare(facts, *entry, 0);
            }
        }
    }

private:

    auto read_copies(const parsed_expression& text, facts& facts, scope_point point, bool contract) -> void {
        if (summary_ != nullptr || text.empty()) return;
        copies_.read(text, point, contract, [&](const scope_model::entry& entry)
                         -> std::optional<std::vector<const scope_model::entry*>> {
            const auto* local = facts.locals.find(&entry);
            if (local == nullptr) return std::nullopt;
            auto result = std::vector<const scope_model::entry*>{};
            for (const auto* values : {&local->held, &local->to, &local->range}) {
                for (const auto& value : *values) {
                    if (value.root != &entry) result.push_back(value.root);
                }
            }
            return result;
        }, facts.copies);
    }

    // The category of a class: its marking, or else what its shape infers.
    [[nodiscard]] auto category(type_ref type) const -> gsl_category {
        const auto& found = code_.info(type);
        if (found.attribute != gsl_category::none) return found.attribute;
        return found.inferred;
    }

    // A borrow: a pointer, or a value that refers into another object.
    [[nodiscard]] auto borrow(type_ref type) const -> bool {
        const auto kind = category(type);
        if (kind == gsl_category::pointer) return true;
        if (kind != gsl_category::none) return false;
        return code_.info(type).may_refer && !code_.info(type).holds;
    }

    // An owner of data that borrows refer into, whose non-const use ends them.
    [[nodiscard]] auto owner(type_ref type) const -> bool {
        const auto kind = category(type);
        if (kind == gsl_category::owner) return true;
        if (kind != gsl_category::none) return false;
        return code_.info(type).holds;
    }

    [[nodiscard]] auto name_at(const expression_text& text, std::size_t index, scope_point point) const
        -> const scope_model::entry* {
        return typed_detail::name_at(in_.names, scopes_, text, index, point);
    }

    // The range of the range for loop whose parameter is `entry`.
    [[nodiscard]] auto range_of(const scope_model::entry& entry) const -> const range_value* {
        for (const auto& [statement, range] : ranges_) {
            const auto& loop = statement->as<statement::loop_form>();
            if (loop.range_parameter && scopes_.declared_as(*loop.range_parameter) == &entry) return &range;
        }
        return nullptr;
    }

    // What the elements of `node`, a range or an owner, are in: what an
    // owner owns, or what a borrow refers into.
    [[nodiscard]] auto contents(const expression_text& text, const expression& node, const referents& value) const
        -> loans {
        const auto type = code_.type_of(text, node);
        if (type && borrow(*type)) return value.to;
        return value.in;
    }

    // What the values of the elements of `node`, a range, refer into: those
    // of a holder's, as a vector of views.
    [[nodiscard]] auto elements_refer(const expression_text& text, const expression& node, const referents& value) const
        -> loans {
        const auto type = code_.type_of(text, node);
        if (!type || borrow(*type)) return {};
        return value.to;
    }

    // After the body of a range for loop, its range must not have changed.
    auto check_range(const statement& statement, const parsed_expression& text, path& state,
                     const view_context& context) -> void {
        const auto* loop = std::get_if<statement::loop_form>(&statement.form);
        if (statement.kind != statement_kind::for_statement || loop == nullptr || &text != &loop->next ||
            !loop->range_parameter) {
            return;
        }
        const auto* entry = scopes_.declared_as(*loop->range_parameter);
        const auto* local = entry != nullptr ? state.facts.locals.find(entry) : nullptr;
        if (local == nullptr || local->range_state == validity::valid || !local->range_ended ||
            local->range_ended->moved || summary_ != nullptr) {
            return;
        }
        const auto& ended = *local->range_ended;
        if (!first_report(entry, ended.at, range_invalidated_code, context)) return;
        const auto shown = ended.assumed.empty() && !ended.kept;
        const auto what = ended.frame ? ", which the coroutine of the enclosing for loop over " + local->range_name + " reads"
                                      : ", the range of the enclosing for loop over " + local->range_name +
                                            ", which invalidates its iteration";
        const auto fix = !shown      ? hint(ended, local->range_name)
            : ended.frame            ? " - take that parameter of the coroutine by value, or change " + ended.owner + " after the loop"
                                     : " - change " + ended.owner + " after the loop, or loop over its indexes";
        context.diagnostics->push_back({range_invalidated_code, ended.severity(), ended.at,
            "'" + ended.site + "' " + (local->range_state == validity::invalid ? "" : "may ") +
            "change" + (local->range_state == validity::invalid ? "s" : "") + " " + ended.owner + what + fix});
    }

    [[nodiscard]] auto first_report(const scope_model::entry* entry, source_span at, std::string_view code,
                                    const view_context& context, bool carried = false) -> bool {
        return (context.loop_diagnostics == nullptr || carried) &&
            reported_.insert({entry, at.begin.line, at.begin.column, code}).second;
    }

    // Reports the use at `at` of the borrow `entry`, whose state is not
    // valid: `how` it uses what it refers into, after its name.
    auto report_use(const scope_model::entry* entry, const view_local& local, source_span at, const view_context& context,
                    std::string_view how = "") -> void {
        if (summary_ != nullptr) return;
        const auto report = [&](const ending& ended, bool maybe, std::vector<diagnostic>& into) {
            const auto line = std::to_string(ended.at.begin.line);
            const auto partly = maybe && ended.partly;
            auto message = local.name + std::string{how} + (partly ? " may refer into " : " refers into ") + ended.owner;
            if (ended.freed) message = local.name + " points to what '" + ended.site + "' on line " + line + " ended";
            else if (ended.scope) message += ", declared on line " + line + ", whose scope has ended";
            else if (ended.moved) message += ", which '" + ended.site + "' on line " + line + " moves from";
            else if (ended.frame) message += ", which '" + ended.site + "' on line " + line + " changes";
            else message += ", which '" + ended.site + "' on line " + line + " may invalidate";
            if (maybe && !partly) message += ", on some path to here";
            message += !how.empty() && ended.scope ? " - join it before that, or declare " + ended.owner + " before " + local.name
                                                   : hint(ended, local.name);
            into.push_back({maybe ? "maybe-invalidated-view" : invalidated_view_code, ended.severity(), at,
                            std::move(message)});
        };
        if (local.carried && context.loop_diagnostics != nullptr &&
            first_report(entry, local.carried->at, invalidated_view_code, context, true)) {
            report(*local.carried, true, *context.loop_diagnostics);
        }
        if (local.state == validity::valid || !local.ended ||
            !first_report(entry, local.ended->at, invalidated_view_code, context)) {
            return;
        }
        report(*local.ended, local.state == validity::maybe, *context.diagnostics);
    }

    // Ends the loans of the followed locals that depend on what `objects`
    // own `depth` owners deep, from the objects themselves at 0: only
    // positions with `positions`, and possibly with `conditional`.
    // `through`: the local whose `*` the objects are, which still refers to
    // them. An ending names the local of each loan it ends when it is
    // `referred` or its operand is spelled from another name, as `pp**`.
    // Without `lifetimes`, the change ends no object's lifetime but only
    // moves objects or points elsewhere, so what a handle owns at those
    // levels or deeper keeps its loans. Without `removes`, a marking says the
    // change removes nothing the objects own, so the borrows stored there
    // stay (`escaping-store`). Any change ends the loans of what a
    // coroutine's frame reads within the objects (`loan::frame`); at depth
    // `written`, a write that changes no structure, only those.
    auto end(facts& facts, const loans& objects, std::uint8_t depth, bool positions, bool conditional,
             const std::shared_ptr<const ending>& why, const scope_model::entry* through = nullptr, bool lifetimes = true,
             bool removes = true) -> void {
        if (objects.empty()) return;
        const auto structure = depth != written;
        if (!conditional && removes && structure && !facts.escapes.empty()) take_escapes(facts, objects, depth, false);
        if (summary_ != nullptr && depth > 0 && structure) {
            for (const auto& object : objects) {
                if (!summarized(object)) continue;
                // The owner whose structure changes, `depth` - 1 owners into the object.
                auto changed = loans{object};
                for (auto count = 1; count < depth; ++count) changed = owned(changed, false);
                add(summary_->invalidated, changed);
                if (why->assumed.empty()) add(summary_->certain, changed);
                if (lifetimes) add(summary_->lifetimes, changed);
                if (!positions) add(summary_->addresses, changed);
            }
        }
        const auto ending_object = [&](const loan& value) {
            return std::ranges::find_if(objects, [&](const loan& object) {
                const auto first = object.level + depth;
                return object.root == value.root && object.referent == value.referent && overlaps(object.path, value.path) &&
                    (value.frame || (structure && value.level >= first && (!positions || value.position) &&
                                     (lifetimes || (value.handled >> (std::max(first, 1) - 1)) == 0)));
            });
        };
        const auto ends = [&](const loan& value) { return ending_object(value) != objects.end(); };
        // A loan that ends, or of an object whose parts' loans among `held` end,
        // as a holder's of a string whose characters a change moves.
        const auto covered = [&](const loans& held, const loan& value) {
            return std::ranges::any_of(held, [&](const loan& other) {
                return ends(other) && other.root == value.root && other.referent == value.referent &&
                    overlaps(other.path, value.path);
            });
        };
        const auto named = [&](const loans& held) {
            auto found = *why;
            found.kept = std::ranges::all_of(held, [&](const loan& value) { return value.kept || !ends(value); });
            found.returned = found.kept && std::ranges::any_of(held, [&](const loan& value) { return value.returned && ends(value); });
            found.stored = found.kept && std::ranges::any_of(held, [&](const loan& value) { return value.stored && ends(value); });
            found.frame = std::ranges::all_of(held, [&](const loan& value) { return value.frame || !ends(value); });
            found.partly = !std::ranges::all_of(held, [&](const loan& value) { return covered(held, value); });
            const auto same = found.kept == why->kept && found.returned == why->returned && found.stored == why->stored &&
                found.frame == why->frame && found.partly == why->partly;
            for (const auto& value : held) {
                const auto object = ending_object(value);
                if (object == objects.end() || object->root == &this_object || object->referent) continue;
                if (!why->referred && leading_name(why->owner) == object->root->name && same) return why;
                found.owner = object->root->name;
                return std::make_shared<const ending>(std::move(found));
            }
            return same ? why : std::make_shared<const ending>(std::move(found));
        };
        // An ending shown replaces an assumed one of the same state.
        const auto replaces = [&](const std::shared_ptr<const ending>& old, const loans& held) {
            return old && old->severity() == diagnostic_severity::warning &&
                named(held)->severity() == diagnostic_severity::error;
        };
        // A coroutine's frame reads all it keeps, so ending one of them ends its result.
        const auto state_after = [&](const loans& held, validity state) {
            if (std::ranges::none_of(held, ends)) return state;
            const auto frame = std::ranges::any_of(held, [&](const loan& value) { return value.frame && ends(value); });
            const auto all = std::ranges::all_of(held, [&](const loan& value) { return covered(held, value); });
            return !conditional && (frame || all) ? validity::invalid
                : state == validity::invalid ? validity::invalid : validity::maybe;
        };
        for (const auto* entry : facts.locals.marked(view_local::tracked | view_local::ranged)) {
            if (entry == through) continue;
            const auto& local = facts.locals.at(entry);
            const auto state = state_after(local.held, local.state);
            const auto range_state = state_after(local.range, local.range_state);
            const auto again = state != validity::valid && state == local.state && replaces(local.ended, local.held);
            const auto range_again = range_state != validity::valid && range_state == local.range_state &&
                replaces(local.range_ended, local.range);
            if (state == local.state && range_state == local.range_state && !again && !range_again) continue;
            auto& changed = facts.locals.edit(entry);
            if (state != changed.state || again) {
                changed.state = state;
                changed.ended = named(changed.held);
            }
            if (range_state != changed.range_state || range_again) {
                changed.range_state = range_state;
                changed.range_ended = named(changed.range);
            }
        }
    }

    // Whether ending `objects` one owner deep may end a loan of a followed
    // local or, in a summary, record an invalidation.
    [[nodiscard]] auto ends_any(const facts& facts, const loans& objects) const -> bool {
        if (summary_ != nullptr && std::ranges::any_of(objects, [&](const loan& object) { return summarized(object); })) {
            return true;
        }
        const auto ends = [&](const loan& value) {
            return std::ranges::any_of(objects, [&](const loan& object) {
                return object.root == value.root && object.referent == value.referent &&
                    overlaps(object.path, value.path) && (value.frame || value.level >= object.level + 1);
            });
        };
        for (const auto* entry : facts.locals.marked(view_local::tracked | view_local::ranged)) {
            const auto& local = facts.locals.at(entry);
            if (std::ranges::any_of(local.held, ends) || std::ranges::any_of(local.range, ends)) return true;
        }
        return false;
    }

    // A write by `node` of `operand`, whose objects are `objects`, or of a
    // part of them, which may change no structure: it ends the loans of what
    // a coroutine's frame reads there.
    auto write(const loans& objects, const expression_text& text, const expression& node, const expression& operand,
               reading& reader) -> void {
        end(reader.state.facts, objects, written, false, reader.conditional,
            std::make_shared<const ending>(ending{token_at(text, node.first, reader.statement),
                                                  typed_detail::written(text, node), spelled(text, operand), false, false}));
    }

    // The places of what a Cpp1 callee's object (`parameter` none) or its
    // parameter binds or points to whose structure its body may change. A
    // call that runs no body known here, as a virtual one, changes the
    // operand that it may change, `changes`; a const member function with
    // none changes its object's mutable owners.
    [[nodiscard]] auto changed_places(const callee_info& callee, std::optional<std::size_t> parameter, bool changes) const
        -> std::vector<body_effect::place> {
        const auto effect = code_.known().effect(callee.function, callee.dispatched);
        const auto operand = parameter ? static_cast<std::int32_t>(*parameter) : body_effect::object_operand;
        auto result = std::vector<body_effect::place>{};
        if (!effect.known) {
            if (changes) result.push_back({operand, 0, "", true, true, true});
            return result;
        }
        std::ranges::copy_if(effect.changes, std::back_inserter(result),
                             [&](const body_effect::place& value) { return value.operand == operand; });
        return result;
    }

    // Ends the borrows of what the places `changed` of an operand whose
    // value is `value` own: an owner's members. A change through a pointer
    // that may point anywhere is also of what the operand holds and, when
    // what changes may own anything, of what the operand itself owns, since
    // the pointer may point into it. A borrow's or a holder's changes
    // through its pointers are of what it refers into. A change assumed of
    // a call of `callee` says why.
    auto end_changed(facts& facts, const std::vector<body_effect::place>& changed, const referents& value, bool is_owner,
                     bool pointer, bool conditional, const std::shared_ptr<const ending>& known, const callee_info& callee,
                     const scope_model::entry* through) -> void {
        for (const auto& place : changed) {
            const auto why = place.assumed ? assumed(known, reason(callee.function, callee.dispatched)) : known;
            if (is_owner) {
                const auto objects = place.path.empty() ? value.in : member_of(value.in, place.path);
                end(facts, objects, static_cast<std::uint8_t>(place.depth + 1), place.positions, conditional,
                    why, through, place.ends);
            }
            if (!place.known && place.owns) end(facts, value.in, 1, place.positions, conditional, why, through, place.ends);
            if (place.depth == 0 || value.to.empty() || (is_owner && place.known) || (!is_owner && place.known && !pointer)) {
                continue;
            }
            auto referred = *why;
            referred.referred = true;
            end_through(facts, value.to, static_cast<std::uint8_t>(place.depth - 1), conditional,
                        std::make_shared<const ending>(std::move(referred)), place.ends, place.positions);
        }
    }

    // What the values of the objects `values` refer into, `times` over: a
    // followed borrow's or holder's loans, or for an input of a summarized
    // function, its referents one further. P1179's pset of a pset.
    [[nodiscard]] auto values_of(const facts& facts, loans values, std::uint8_t times = 1) const -> loans {
        for (; times > 0 && !values.empty(); --times) {
            auto result = loans{};
            for (const auto& value : values) {
                if (value.referent > 0) {
                    const auto further = static_cast<std::uint8_t>(std::min(value.referent + 1, int{deepest}));
                    add(result, {loan{value.root, "", 0, false, further}});
                    continue;
                }
                const auto* local = facts.locals.find(value.root);
                if (local != nullptr && (local->borrow || local->holder)) add(result, local->held);
            }
            values = std::move(result);
        }
        return values;
    }

    // The objects `depth` pointers past an operand of `type` whose value is
    // `value`: at 0 the object; deeper, for an owner what it owns, else what
    // its value refers into and then what the values there do.
    // Past a borrow that an owner holds (`body_effect::place::borrows`), what its borrows refer into.
    [[nodiscard]] auto objects_at(const facts& facts, type_ref type, const referents& value, std::uint8_t depth,
                                  bool borrows = false) const -> loans {
        if (depth == 0) return value.in;
        if (borrows && owner(type)) return value.to;
        if (!owner(type)) return values_of(facts, value.to, static_cast<std::uint8_t>(depth - 1));
        auto result = value.in;
        for (auto count = 0; count < depth; ++count) result = owned(result, false, {}, count == 0 && code_.info(type).handle);
        return result;
    }

    // Ends the borrows of what the objects `hops` pointers past `objects`
    // own, each pointer followed either to what an object owns or to what a
    // followed borrow refers into.
    auto end_through(facts& facts, const loans& objects, std::uint8_t hops, bool conditional,
                     const std::shared_ptr<const ending>& why, bool lifetimes, bool positions) -> void {
        end(facts, objects, static_cast<std::uint8_t>(hops + 1), positions, conditional, why, nullptr, lifetimes);
        if (hops > 0) {
            end_through(facts, values_of(facts, objects), static_cast<std::uint8_t>(hops - 1), conditional, why, lifetimes,
                        positions);
        }
    }

    // Whether `node`, whose value is `value`, is a coroutine's result or a
    // copy of one, which holds what the coroutine's frame keeps.
    [[nodiscard]] auto frame_of(const expression_text& text, const expression& node, const referents& value) const
        -> bool {
        const auto made_by = code_.callee_of(text, ungrouped(text.tokens, node));
        return (made_by && made_by->coroutine) || std::ranges::any_of(value.to, &loan::frame);
    }

    // The items of a list `(a, b)`, or the single value, as `read_list` reads them.
    [[nodiscard]] static auto items_of(const expression_text& text, const expression& written)
        -> std::vector<const expression*> {
        const auto& node = ungrouped(text.tokens, written);
        if (node.kind != expression_kind::group) return {&node};
        auto result = std::vector<const expression*>{};
        for (const auto& child : node.children) result.push_back(&child);
        return result;
    }

    // The pointer arguments `arguments`, whose values are `values`, that a
    // call of `callee` gives to parameters marked `cpp2::takes_ownership`,
    // which end the lifetime of what they point to, now or through the owner
    // the call makes or changes. One that refers into an object of the
    // program, as `x&`, `u.get()` or `v.data()` do, is `owned-borrow`, since
    // that object's scope or owner ends it too. A pointer local given
    // otherwise refers afterwards into what `owner` owns, or after a call
    // `ends` that makes no owner, to an object whose lifetime has ended.
    auto take_ownership(const callee_info& callee, const expression_text& text,
                        const std::vector<const expression*>& arguments, const std::vector<referents>& values,
                        const std::optional<loans>& owner, facts& facts, const view_context& context,
                        scope_point point, source_span statement, bool conditional,
                        const expression* ends = nullptr) -> void {
        for (std::size_t index = 0; index < arguments.size() && index < values.size(); ++index) {
            const auto* parameter = callee.parameter(index);
            if (parameter == nullptr || !parameter->takes_ownership) continue;
            const auto* written = &ungrouped(text.tokens, *arguments[index]);
            if (written->kind == expression_kind::argument && !written->children.empty()) {
                written = &ungrouped(text.tokens, written->children.back());
            }
            const auto& argument = *written;
            const auto type = code_.type_of(text, argument);
            if (!type || !code_.info(*type).pointer) continue;
            const auto at = token_at(text, argument.first, statement);
            const auto& to = values[index].to;
            const auto origin = first_shown(to, [](const loan& value) { return value.referent == 0 && !value.placed; });
            if (origin != to.end()) {
                if (summary_ != nullptr || !first_report(origin->root, at, owned_borrow_code, context)) continue;
                const auto* found = facts.locals.find(origin->root);
                const auto into = origin->root == &this_object ? std::string{"this"}
                    : found != nullptr                       ? found->name : origin->root->name;
                auto name = rule_free_name(name_of(callee.function));
                if (callee.constructor) name.resize(name.rfind("::") == std::string::npos ? name.size() : name.rfind("::"));
                const auto* takes = callee.constructor || owner ? "' takes ownership of what " : "' ends the lifetime of what ";
                context.diagnostics->push_back({owned_borrow_code, severity_of(*origin), at,
                    "'" + name + takes + spelled(text, argument) + " points to, in " + into +
                    ", whose scope or owner ends it too - give it only a pointer that nothing else owns, as "
                    "'release()' returns" + kept_hint(*origin)});
                continue;
            }
            const auto* entry = argument.kind == expression_kind::name && argument.last == argument.first + 1
                ? name_at(text, argument.first, point) : nullptr;
            const auto* local = entry != nullptr ? facts.locals.find(entry) : nullptr;
            if (local == nullptr || !local->borrow || (!owner && !ends)) continue;
            auto& changed = facts.locals.edit(entry);
            if (owner) {
                if (conditional) add(changed.held, owned(*owner, false));
                else {
                    changed.held = owned(*owner, false);
                    changed.state = validity::valid;
                    changed.ended.reset();
                }
                continue;
            }
            auto freed = ending{at, typed_detail::written(text, *ends), changed.name};
            freed.freed = true;
            if (!conditional || changed.state == validity::invalid) changed.state = validity::invalid;
            else changed.state = validity::maybe;
            changed.ended = std::make_shared<const ending>(std::move(freed));
        }
    }

    // The objects a constructor `callee` may keep, as it may keep a pointer
    // argument: each argument of `items` it takes by reference other than a
    // forwarding one, which passes on a value, that it may (`may_keep`).
    [[nodiscard]] auto kept(const std::optional<callee_info>& callee, const std::vector<referents>& items) const -> loans {
        auto result = loans{};
        if (!callee || !callee->constructor) return result;
        for (std::size_t index = 0; index < items.size() && index < callee->parameters.size(); ++index) {
            const auto& parameter = callee->parameters[index];
            if (code_.info(parameter.type).reference && parameter.may_keep && parameter.how != passing::move &&
                parameter.how != passing::forward) {
                for (auto value : items[index].in) {
                    value.kept = true;
                    add(result, {value});
                }
            }
        }
        return result;
    }

    // `value`, of `argument`, as the parameter `index` of `callee` takes it:
    // a borrow or a holder, or a reference to one, made from an argument of
    // another type, as a `std::string_view` from a string, or from a list,
    // refers into what that object does.
    [[nodiscard]] auto as_parameter(const facts& facts, const callee_info& callee, std::size_t index, referents value,
                                    const expression_text& text, const expression& argument) -> referents {
        const auto* parameter = callee.parameter(index);
        if (parameter == nullptr) return value;
        const auto& kind = code_.info(parameter->type);
        const auto bound = kind.reference ? kind.pointee : std::optional{parameter->type};
        const auto type = code_.type_of(text, argument);
        if (bound && is_list(text, argument)) value.to = holds(facts, *bound, initializer_of(text, argument, value), std::nullopt);
        else if (bound && (borrow(*bound) || code_.info(*bound).may_refer) && type && !code_.known().same(*bound, *type)) {
            value.to = stored(*bound, initialized{value, &text, &argument});
        }
        if (converted(callee, index, text, argument)) {
            value.in.clear();
            if (summary_ == nullptr) value.in.push_back(loan{temporary_of(text, ungrouped(text.tokens, argument), *bound, true), "", 0});
        }
        return value;
    }

    // The type of the temporary that the reference parameter `index` of
    // `callee` binds, made from `argument` of another type, as a
    // `std::string` from a literal. None for an object of a class derived
    // from it, or for one that refers, whose conversion may give a reference.
    [[nodiscard]] auto converted(const callee_info& callee, std::size_t index, const expression_text& text,
                                 const expression& argument) const -> std::optional<type_ref> {
        const auto* parameter = callee.parameter(index);
        if (parameter == nullptr || !code_.info(parameter->type).reference) return std::nullopt;
        const auto bound = code_.info(parameter->type).pointee;
        const auto type = code_.type_of(text, argument);
        if (!bound || !type || !code_.info(*bound).declaration || code_.known().same(*bound, *type)) return std::nullopt;
        const auto& from = code_.info(*type);
        if (from.reference || std::ranges::find(from.bases, *code_.info(*bound).declaration) != from.bases.end() ||
            (from.declaration && !owner(*type) && from.may_refer)) {
            return std::nullopt;
        }
        return bound;
    }

    // What an object of type `target` that `value` initializes refers into:
    // what its constructor `callee` stores into it, when its body says all
    // it stores, else what `stored` and `kept` say.
    [[nodiscard]] auto holds(const facts& facts, type_ref target, const initialized& value,
                             const std::optional<callee_info>& callee) -> loans {
        return used_by(target, held_by(facts, target, value, callee));
    }

    // `values`, which an object of `type` holds, `running` if it `runs`.
    [[nodiscard]] auto used_by(type_ref type, loans values) const -> loans {
        if (code_.info(type).runs) {
            for (auto& each : values) each.running = true;
        }
        return values;
    }

    [[nodiscard]] auto held_by(const facts& facts, type_ref target, const initialized& value,
                               const std::optional<callee_info>& callee) -> loans {
        // A prvalue of its type is the object.
        const auto list = value.text != nullptr && value.node != nullptr && is_list(*value.text, *value.node);
        if (value.text != nullptr && value.node != nullptr && !list) {
            const auto type = code_.type_of(*value.text, *value.node);
            if (type && code_.known().same(target, *type) &&
                code_.category_of(*value.text, *value.node) == value_category::prvalue) {
                return value.value.to;
            }
        }
        if (const auto elements = list ? listed(target, callee) : std::vector<type_ref>{}; !elements.empty()) {
            const auto nodes = items_of(*value.text, *value.node);
            auto result = loans{};
            for (std::size_t index = 0; index < nodes.size() && index < value.items.size(); ++index) {
                const auto& given = value.items[index];
                // A map's item is a list of a key and a value, or a pair.
                if (elements.size() == 2) {
                    const auto item = initializer_of(*value.text, *nodes[index], given);
                    const auto parts = items_of(*value.text, *nodes[index]);
                    if (parts.size() != 2 || item.items.size() != 2) add(result, given.to);
                    else {
                        for (std::size_t at = 0; at < 2; ++at) {
                            add(result, item_of(facts, elements[at], *value.text, *parts[at], item.items[at]));
                        }
                    }
                }
                else add(result, item_of(facts, elements.front(), *value.text, *nodes[index], given));
            }
            return result;
        }
        if (callee && value.text != nullptr && value.node != nullptr) {
            // The items of a list `(a, b)`, or the single value.
            const auto& list = ungrouped(value.text->tokens, *value.node);
            auto items = value.items;
            for (std::size_t index = 0; index < items.size(); ++index) {
                const auto& item = list.kind == expression_kind::group && index < list.children.size() ? list.children[index]
                                                                                                        : list;
                items[index] = as_parameter(facts, *callee, index, std::move(items[index]), *value.text, item);
            }
            if (auto marked = captured(facts, *callee, *value.text, items_of(*value.text, *value.node), items)) return *marked;
            if (auto exact = constructed(facts, target, *callee, items)) return *exact;
        }
        else if (callee) {
            if (auto exact = constructed(facts, target, *callee, value.items)) return *exact;
        }
        if (!callee && value.text != nullptr && value.node != nullptr) {
            const auto& list = ungrouped(value.text->tokens, *value.node);
            auto nodes = std::vector<const expression*>{};
            if (list.kind == expression_kind::group) {
                for (const auto& child : list.children) nodes.push_back(&child);
            }
            else nodes.push_back(&list);
            if (auto exact = aggregated(facts, target, *value.text, nodes, value.items)) return *exact;
        }
        auto result = stored_by(target, value, callee);
        if (code_.info(target).may_refer) add(result, kept(callee, value.items));
        return result;
    }

    // The type of the elements that the items of a list `(a, b)` initialize,
    // or a map's key and value: those of the `std::initializer_list` that the
    // constructor `callee` takes, or of `target`, one, a `std::array` or, with
    // no `callee` known, a standard container. None for another type.
    [[nodiscard]] auto listed(type_ref target, const std::optional<callee_info>& callee) const -> std::vector<type_ref> {
        const auto* first = callee ? callee->parameter(0) : nullptr;
        if (callee && first == nullptr) return {};
        const auto made = first == nullptr ? target : code_.info(first->type).pointee.value_or(first->type);
        const auto& kind = code_.info(made);
        if (!kind.declaration || kind.arguments.empty()) return {};
        const auto name = name_of(*kind.declaration);
        const auto takes = name == "std::initializer_list" ||
            (!callee && (name == "std::array" || (kind.owner && library(name))));
        if (!takes) return {};
        if (name.ends_with("map") && kind.arguments.size() > 1) return {kind.arguments[0], kind.arguments[1]};
        return {kind.arguments.front()};
    }

    // What an object of type `target` that the item `node` of a list
    // initializes, whose value is `value`, refers into.
    [[nodiscard]] auto item_of(const facts& facts, type_ref target, const expression_text& text, const expression& node,
                               const referents& value) -> loans {
        return is_list(text, node) ? holds(facts, target, initializer_of(text, node, value), std::nullopt)
                                   : stored(target, initialized{value, &text, &node});
    }

    // What an aggregate `target` initialized from `items`, the values of
    // `nodes`, refers into: what each item does as the element it
    // initializes, in order (`type_info::elements`). None for a single item
    // of `target`'s type, a copy.
    [[nodiscard]] auto aggregated(const facts& facts, type_ref target, const expression_text& text,
                                  const std::vector<const expression*>& nodes, const std::vector<referents>& items)
        -> std::optional<loans> {
        const auto& elements = code_.info(target).elements;
        if (items.empty() || items.size() != nodes.size() || items.size() > elements.size()) return std::nullopt;
        if (const auto type = code_.type_of(text, *nodes.front()); items.size() == 1 && type && code_.known().same(*type, target)) {
            return std::nullopt;
        }
        auto result = loans{};
        for (std::size_t index = 0; index < items.size(); ++index) {
            add(result, item_of(facts, elements[index], text, *nodes[index], items[index]));
        }
        return result;
    }

    // What `stored` says an object of `target` made by `callee` refers into.
    // For a class not marked `gsl::Pointer`, made by a constructor whose body
    // does not say what it stores from a value of another type, that is
    // assumed, and nothing when it takes the value by a reference that it may
    // not keep; a `std::function` or `std::any` holds a copy of that value.
    [[nodiscard]] auto stored_by(type_ref target, const initialized& value, const std::optional<callee_info>& callee) const
        -> loans {
        auto result = stored(target, value);
        if (!callee || !callee->constructor || code_.info(target).attribute == gsl_category::pointer || code_.info(target).erases ||
            value.text == nullptr || value.node == nullptr) {
            return result;
        }
        const auto type = type_of_value(value);
        if (type && code_.known().same(target, *type)) return result;
        const auto* first = callee->parameter(0);
        if (first != nullptr && !first->may_keep && code_.info(first->type).reference) return {};
        for (auto& each : result) each.kept = true;
        return result;
    }

    // What an object that keeps `value`, the argument of `parameter`
    // (`parameter_info::captured_by`), refers into.
    [[nodiscard]] auto captured(const facts& facts, const parameter_info& parameter, const initialized& value) const -> loans {
        if (parameter.captured_elements) {
            // A container holds what its elements do. An iterator or a view
            // refers into the object it walks, whose borrows its elements
            // are, or into which they are made to refer, as a
            // `std::views::transform` makes views of strings.
            const auto type = code_.info(parameter.type).pointee.value_or(parameter.type);
            if (code_.info(parameter.type).reference && category(type) == gsl_category::owner) return value.value.to;
            auto result = loans{};
            for (const auto& walked : value.value.to) {
                const auto* local = walked.referent == 0 ? facts.locals.find(walked.root) : nullptr;
                const auto plain = local != nullptr && !local->borrow && !local->holder;
                add(result, plain ? loans{walked} : values_of(facts, {walked}));
            }
            return result;
        }
        return stored(parameter.captured_as.value_or(code_.info(parameter.type).pointee.value_or(parameter.type)), value);
    }

    // What an object that the constructor `callee`, marked to keep some of its
    // arguments `items`, the values of `nodes`, makes refers into.
    [[nodiscard]] auto captured(const facts& facts, const callee_info& callee, const expression_text& text,
                                const std::vector<const expression*>& nodes, const std::vector<referents>& items) const
        -> std::optional<loans> {
        if (!callee.constructor || nodes.size() != items.size()) return std::nullopt;
        auto result = std::optional<loans>{};
        for (std::size_t index = 0; index < items.size() && index < callee.parameters.size(); ++index) {
            const auto& parameter = callee.parameters[index];
            if (parameter.captured_by.empty()) continue;
            if (!result) result.emplace();
            add(*result, captured(facts, parameter, {items[index], &text, nodes[index]}));
        }
        return result;
    }

    // What a constructor `callee` of `made` stores into its object from its
    // arguments, whose values are `items`, when its body says all it stores
    // there. A type that holds a copy of a value of a type it does not name,
    // as `std::function`, keeps what the body does not show.
    [[nodiscard]] auto constructed(const facts& facts, type_ref made, const callee_info& callee,
                                   const std::vector<referents>& items) const -> std::optional<loans> {
        if (!callee.constructor || (code_.info(made).may_refer && !code_.info(made).refers)) return std::nullopt;
        const auto held = held_arguments(code_.known().effect(callee.function, false));
        if (!held) return std::nullopt;
        auto result = loans{};
        for (const auto& [into, from] : *held) {
            const auto index = static_cast<std::size_t>(from.operand);
            if (index >= items.size() || index >= callee.parameters.size()) return std::nullopt;
            const auto parameter = callee.parameters[index].type;
            const auto bound = code_.info(parameter).reference ? code_.info(parameter).pointee : std::optional{parameter};
            if (!bound) return std::nullopt;
            // A smart pointer made from another takes over or shares what that one owns.
            if (from.depth > 0 && !from.borrows && code_.info(made).handle && code_.info(*bound).handle) continue;
            add(result, objects_at(facts, *bound, items[index], from.depth, from.borrows));
        }
        return result;
    }

    // What a value of `node` stored in an object of type `target` refers
    // into: for a reference, what the glvalue is in; for a borrow, what the
    // value refers into, or the data of an owner it views, as a
    // `std::string_view` of a `std::string`.
    [[nodiscard]] auto stored(type_ref target, const initialized& value) const -> loans {
        return used_by(target, stored_in(target, value));
    }

    // The type of `value`, or of the temporary made from it to pass it.
    [[nodiscard]] auto type_of_value(const initialized& value) const -> std::optional<type_ref> {
        if (value.value.in.size() == 1 && value.value.in.front().level == 0) {
            const auto made = temporaries_.find(value.value.in.front().root);
            if (made != temporaries_.end() && made->second.made) return made->second.type;
        }
        return code_.type_of(*value.text, *value.node);
    }

    [[nodiscard]] auto stored_in(type_ref target, const initialized& value) const -> loans {
        const auto& kind = code_.info(target);
        if (kind.reference) return value.value.in;
        if (!borrow(target) && !kind.may_refer) return {};
        if (!value.value.to.empty()) return value.value.to;
        // A type that erases the type of what it holds, as `std::any`, holds a copy of an owner.
        if (kind.erases) return {};
        const auto type = type_of_value(value);
        if (!type || !owner(*type) || code_.known().same(target, *type)) return {};
        const auto copies = [&](type_ref held) {
            return std::ranges::any_of(kind.arguments, [&](type_ref argument) { return code_.known().same(argument, held); });
        };
        if (copies(*type)) return {};
        // A standard class copies what another holds of a type among its own
        // arguments, as `std::expected<T, E>` does the `E` of a `std::unexpected<E>`.
        const auto& from = code_.info(*type);
        if (!from.owner && !from.arguments.empty() && kind.declaration && library(name_of(*kind.declaration)) &&
            std::ranges::all_of(from.arguments, [&](type_ref each) { return !code_.info(each).holds || copies(each); })) {
            return {};
        }
        return owned(value.value.in, false);
    }

    // The declaration a callee or type names, as a qualified name.
    [[nodiscard]] auto name_of(decl_ref declaration) const -> std::string {
        return rule_free_name(code_.known().decl(declaration).qualified_name);
    }

    // Why a call of `function`, which may run an override when `dispatched`,
    // is assumed to change what no body known here changes.
    [[nodiscard]] auto reason(decl_ref function, bool dispatched) const -> std::string {
        const auto name = "'" + name_of(function) + "'";
        return dispatched ? name + " may run an override" : "the body of " + name + " or of a function it calls is not known here";
    }

    static auto rule_free_name(std::string name) -> std::string {
        if (const auto open = name.find('<'); open != std::string::npos) {
            const auto close = name.rfind('>');
            name.erase(open, close == std::string::npos ? std::string::npos : close - open + 1);
        }
        return name;
    }

    // Records what a summarized function's returned value refers into.
    auto returned(const expression_text& text, const expression& node, const referents& value, const facts& facts) -> void {
        if (function_ == nullptr) return;
        // A coroutine's result keeps what its frame does.
        if (frame_of(text, node, value)) {
            add(summary_->result.to, value.to);
            return;
        }
        const auto form = return_form_of(*function_);
        // A declared result is initialized from the value, as a `std::string_view` from a string.
        if (const auto declared = form == return_form::declared
                ? code_.any_type_at(cpp2_ref{0, function_->type.span, node_kind::type}) : std::nullopt) {
            add(summary_->result.to, holds(facts, *declared, initializer_of(text, node, value), std::nullopt));
            return;
        }
        const auto type = code_.type_of(text, node);
        if (form == return_form::deduced_forwarding || form == return_form::declared_forwarding ||
            form == return_form::deduced_forwarding_ref || form == return_form::implicit_deduced) {
            const auto value_kind = code_.category_of(text, node);
            if (value_kind && *value_kind != value_category::prvalue) add(summary_->result.in, value.in);
        }
        if (type && (code_.info(*type).may_refer || borrow(*type))) {
            add(summary_->result.to, value.to.empty() && type && !code_.info(*type).reference
                                         ? loans{} : value.to);
        }
    }

    // The summaries of the bodies that a call of `callee` may run: its own,
    // and for a virtual function, its overriders' when the program defines
    // all of them, without a pure virtual function's. Empty when one is not known.
    auto summaries_of(const callee_info& callee) -> std::vector<const summary*> {
        auto bodies = std::vector<callee_body>{{callee.cpp2_declaration, callee.context}};
        if (callee.dispatched) {
            if (!callee.overriders_known) return {};
            bodies.insert(bodies.end(), callee.overriders.begin(), callee.overriders.end());
        }
        auto result = std::vector<const summary*>{};
        for (const auto& body : bodies) {
            const auto* function = body.cpp2_declaration ? declared_function(*body.cpp2_declaration) : nullptr;
            if (function == nullptr) return {};
            if (callee.dispatched && !has_body(*function) && &body == &bodies.front()) continue;
            const auto& found = summary_of(*function, body.context, callee);
            if (!found.known) return {};
            result.push_back(&found);
        }
        return result;
    }

    [[nodiscard]] auto declared_function(const cpp2_ref& declaration) const -> const ir_declaration* {
        const auto found = in_.functions.find(declaration);
        return found != in_.functions.end() ? found->second : nullptr;
    }

    static auto has_body(const ir_declaration& function) -> bool {
        return function.function_statements || !function.body.empty();
    }

    // The summary of `function` in `context`, called as `callee`.
    auto summary_of(const ir_declaration& function, context_id context, const callee_info& callee) -> const summary& {
        auto& entry = in_.summaries[std::pair{&function, context}];
        if (entry.state != summary::stage::stale) {
            in_.lowest = std::min(in_.lowest, entry.order);
            return entry;
        }
        entry.state = summary::stage::made;
        auto empty = summary{};
        const auto& parameters = function.parameters;
        const auto closure = is_function_expression_name(function.name);
        const auto member = closure || (!parameters.empty() && is_this_parameter(parameters.front()));
        if (!has_body(function) || function.is_generated || member != callee.object.has_value() ||
            std::ranges::any_of(parameters.begin(), parameters.end() - (parameters.empty() ? 0 : 1),
                                [](const parameter& value) { return value.is_variadic; })) {
            return entry;
        }
        for (const auto& value : parameters) {
            if (is_this_parameter(value)) continue;
            empty.parameters.push_back(scopes_.declared_as(value));
        }
        empty.pack = !parameters.empty() && parameters.back().is_variadic;
        if (empty.pack ? callee.parameters.size() + 1 < empty.parameters.size()
                       : empty.parameters.size() != callee.parameters.size()) {
            return entry;
        }
        empty.expression = find_function_expression(in_.input.program.function_expressions, function.name);
        if (empty.expression != nullptr) {
            for (const auto& capture : empty.expression->captures) empty.captures.push_back(scopes_.declared_as(capture));
        }
        empty.known = true;
        empty.state = summary::stage::active;
        empty.order = in_.active++;
        // A stale one starts from what the round before found.
        if (!entry.known) entry = empty;
        entry.state = summary::stage::active;
        entry.order = empty.order;
        const auto lowest = in_.lowest;
        const auto grew = in_.grew;
        const auto first = in_.provisional.size();
        for (auto round = 0;; ++round) {
            in_.lowest = summary::none;
            in_.grew = false;
            auto next = summarized(function, context, empty);
            in_.grew = in_.grew || grows(entry, next);
            entry = std::move(next);
            // Made again with the active one it calls, or complete.
            if (in_.lowest < entry.order || in_.lowest == summary::none || !in_.grew) break;
            const auto together = std::span{in_.provisional}.subspan(first);
            if (round == rounds_limit) {
                for (auto* each : together) each->known = false;
                entry.known = false;
                break;
            }
            for (auto* each : together) each->state = summary::stage::stale;
            in_.provisional.resize(first);
        }
        --in_.active;
        const auto recursive = in_.lowest < entry.order;
        entry.order = recursive ? in_.lowest : summary::none;
        if (recursive) {
            in_.provisional.push_back(&entry);
        }
        else {
            for (auto* each : std::span{in_.provisional}.subspan(first)) each->order = summary::none;
            in_.provisional.resize(first);
        }
        in_.lowest = recursive ? std::min(lowest, in_.lowest) : lowest;
        in_.grew = grew || (recursive && in_.grew);
        entry.state = summary::stage::made;
        return entry;
    }

    // What the body of `function` says, added to `result`, which has its parameters.
    [[nodiscard]] auto summarized(const ir_declaration& function, context_id context, summary result) const -> summary {
        auto analysis = view_analysis{in_, context, &result};
        analysis.set_function(function);
        auto walk = view_analysis::walk{analysis, scopes_};
        auto diagnostics = std::vector<diagnostic>{};
        auto run = view_context{&diagnostics};
        auto state = path{};
        analysis.declare_inputs(function, state.facts, false);
        if (!function.function_statements) {
            analysis.analyze_expression_body(walk, function, state, run);
        }
        else {
            walk.analyze_body(function.function_statements->statements, state, run, function.span);
        }
        return result;
    }

    // `value`, a loan of a summarized function, as the caller's loans:
    // of the object `object` or argument `arguments[index]`. What a
    // closure's capture refers into is what its expression's value did
    // where this function made the closure, else what the closure does.
    auto mapped(const facts& facts, const loans& values, const summary& callee, const referents* object,
                const std::vector<referents>& arguments) const -> loans {
        auto result = loans{};
        const auto made = callee.expression != nullptr ? closures_.find(callee.expression->name) : closures_.end();
        // A function expression that its own body calls has the captures it has.
        const auto itself = callee.expression != nullptr && summary_ != nullptr && summary_->expression == callee.expression;
        for (const auto& value : values) {
            if (value.root == &global_object || (itself && (value.root == &this_object ||
                           std::ranges::find(callee.captures, value.root) != callee.captures.end()))) {
                add(result, {value});
                continue;
            }
            auto from = std::vector<const referents*>{};
            const auto capture = std::ranges::find(callee.captures, value.root);
            if (callee.expression != nullptr && value.root == &this_object) {
                // The object a captured `this` points to.
                if (made != closures_.end() && made->second.size() > callee.captures.size()) {
                    for (const auto& base : values_of(facts, made->second.back(), value.referent)) {
                        add(result, {within_loan(base, value)});
                    }
                }
                else if (object != nullptr) {
                    for (const auto& base : values_of(facts, object->to, value.referent)) {
                        add(result, {within_loan(base, value)});
                    }
                }
                continue;
            }
            if (capture != callee.captures.end()) {
                const auto index = static_cast<std::size_t>(capture - callee.captures.begin());
                if (value.referent > 0 && made != closures_.end() && index < made->second.size()) {
                    for (const auto& base : values_of(facts, made->second[index], value.referent - 1)) {
                        add(result, {within_loan(base, value)});
                    }
                    continue;
                }
                if (object != nullptr) from.push_back(object);
            }
            else if (value.root == &this_object) {
                if (object != nullptr) from.push_back(object);
            }
            else if (const auto found = std::ranges::find(callee.parameters, value.root); found != callee.parameters.end()) {
                const auto index = static_cast<std::size_t>(found - callee.parameters.begin());
                const auto last = callee.pack && index + 1 == callee.parameters.size() ? arguments.size()
                                                                                      : std::min(index + 1, arguments.size());
                for (auto at = index; at < last; ++at) from.push_back(&arguments[at]);
            }
            for (const auto* source : from) {
                const auto bases = value.referent > 0 ? values_of(facts, source->to, value.referent - 1) : source->in;
                for (const auto& base : bases) add(result, {within_loan(base, value)});
            }
        }
        return result;
    }

    // Whether `node` is the implicit `this` of a member function call `f()`.
    [[nodiscard]] auto implicit_object(const expression_text& text, const expression& call, const expression* object) const
        -> bool {
        if (object == nullptr || call.kind != expression_kind::call || object != &call.children.front() ||
            object->kind != expression_kind::name) {
            return false;
        }
        const auto type = code_.type_of(text, *object);
        return !(type && code_.info(*type).declaration);
    }

    // Whether `node` is a function expression, for which the facts have no type.
    [[nodiscard]] static auto closure(const expression_text& text, const expression& node) -> bool {
        const auto& written = ungrouped(text.tokens, node);
        return written.kind == expression_kind::name && written.last == written.first + 1 &&
            is_function_expression_name(text.tokens[written.first].text);
    }

    // The local `p` of an operand `p*`.
    auto pointed_by(const expression_text& text, const expression& operand, reading& reader) -> const scope_model::entry* {
        if (operand.kind != expression_kind::postfix || text.tokens[operand.op].text != "*") return nullptr;
        const auto& pointer = ungrouped(text.tokens, operand.children.front());
        return pointer.kind == expression_kind::name ? local_entry(text, pointer, reader) : nullptr;
    }

    // The values of a call's operands.
    struct call_values final {
        referents object;
        std::vector<referents> arguments;
    };

    auto read_call(const expression_text& text, const expression& node, const callee_info& callee, reading& reader,
                   call_values* read_values = nullptr) -> referents {
        const auto [object, arguments] = operands(text, node, callee);
        auto result = referents{};
        const auto value_kind = code_.category_of(text, node);
        const auto glvalue = value_kind && *value_kind != value_category::prvalue;
        const auto type = code_.type_of(text, node);
        const auto viewing = glvalue || (type && (code_.info(*type).may_refer || borrow(*type)));
        // The operands, in order.
        auto object_value = referents{};
        const auto implicit = implicit_object(text, node, object);
        if (implicit) object_value = this_value();
        else if (object != nullptr) {
            // A call of `operator()` runs what the object holds, as a
            // `std::function`'s closure; another's body may read what it refers to.
            const auto reads = [&] {
                const auto held = code_.type_of(text, *object);
                return held && code_.info(*held).may_refer &&
                    code_.known().effect(callee.function, callee.dispatched).reads_past(body_effect::object_operand);
            };
            reader.part = viewing || callee.finishes_object || name_of(callee.function).ends_with("::operator()") || reads()
                ? use::whole : use::call;
            reader.naming = true;
            object_value = read(text, *object, reader);
        }
        if (node.kind == expression_kind::call && !node.children.empty() && object != &node.children.front() &&
            node.children.front().kind != expression_kind::member &&
            std::ranges::find(arguments, &node.children.front()) == arguments.end()) {
            read(text, node.children.front(), reader);
        }
        // An argument bound to a reference is not accessed by the binding.
        auto values = std::vector<referents>{};
        for (const auto* argument : arguments) {
            const auto index = values.size();
            const auto* parameter = callee.parameter(index);
            reader.naming = parameter != nullptr && code_.info(parameter->type).reference;
            values.push_back(read(text, *argument, reader));
            values.back() = as_parameter(reader.state.facts, callee, index, std::move(values.back()), text, *argument);
        }
        const auto site = std::make_shared<const ending>(
            ending{token_at(text, node.first, reader.statement), typed_detail::written(text, node), "this", false, false});
        const auto ending_of = [&](const expression& operand) {
            auto found = *site;
            const auto& written = ungrouped(text.tokens, operand);
            found.owner = written.kind == expression_kind::argument && !written.children.empty()
                ? spelled(text, written.children.front()) : spelled(text, written);
            return std::make_shared<const ending>(std::move(found));
        };
        const auto* object_values = object != nullptr || implicit ? &object_value : nullptr;
        // The call's own invalidations, before its result.
        const auto summaries = summaries_of(callee);
        const auto known = !summaries.empty();
        for (const auto* summarized : summaries) {
            // Each object or argument whose contents the callee may invalidate.
            for (const auto& value : summarized->invalidated) {
                const auto found = std::ranges::find(summarized->parameters, value.root);
                const auto index = static_cast<std::size_t>(found - summarized->parameters.begin());
                // A parameter taken by value is an object of the callee's own; what its value
                // refers into is the caller's.
                const auto how = value.root == &this_object ? callee.object
                    : index < callee.parameters.size()      ? std::optional{callee.parameters[index].how} : std::nullopt;
                if ((how == passing::copy || how == passing::move) && !value.referent) continue;
                const auto ended = mapped(reader.state.facts, {value}, *summarized, object_values, values);
                const auto* operand = value.root == &this_object ? (implicit ? nullptr : object)
                    : index < arguments.size()                  ? arguments[index] : nullptr;
                auto why = operand != nullptr ? ending_of(*operand) : site;
                // A change through the operand's borrows is of what they refer into, which `end` names.
                if (value.referent) {
                    auto through = *why;
                    through.referred = true;
                    why = std::make_shared<const ending>(std::move(through));
                }
                if (std::ranges::find(summarized->certain, value) == summarized->certain.end()) {
                    why = assumed(why, reason(callee.function, false));
                }
                const auto among = [&](const loans& objects) { return std::ranges::find(objects, value) != objects.end(); };
                end(reader.state.facts, ended, 1, !among(summarized->addresses), reader.conditional, why, nullptr,
                    among(summarized->lifetimes));
            }
        }
        const auto positions = callee.invalidates == invalidation::positions;
        // The changes of an operand whose value is `value`: a marked callee's
        // of an owner's structure; else by its body, looked at only when a
        // borrow may end. `parameter`: the operand's parameter, or none for
        // the object; `how`, how it is passed.
        const auto changes_operand = [&](const referents& value, bool is_owner, std::optional<passing> how,
                                         std::optional<std::size_t> parameter, bool pointer,
                                         const std::shared_ptr<const ending>& why, const scope_model::entry* through) {
            auto& facts = reader.state.facts;
            const auto changing = pointer || (how && changes(*how));
            if (callee.invalidates != invalidation::derived) {
                if (is_owner && (callee.invalidates == invalidation::all || changing)) {
                    end(facts, value.in, 1, positions, reader.conditional, why, through,
                        callee.invalidates != invalidation::moves, callee.invalidates == invalidation::all);
                }
                return;
            }
            const auto stored_into = std::ranges::any_of(facts.escapes, [&](const escape& each) {
                return std::ranges::any_of(value.in, [&](const loan& object) { return by_name(object, facts).root == each.part.root; });
            });
            if (is_owner && value.to.empty() && !stored_into && !ends_any(facts, value.in)) return;
            end_changed(facts, changed_places(callee, parameter, changing), value, is_owner, pointer, reader.conditional,
                        why, callee, through);
        };
        const auto kills = [&](const expression* operand, const referents& value, std::optional<passing> how,
                               std::optional<std::size_t> parameter) {
            if (operand == nullptr || known || callee.invalidates == invalidation::none) return;
            const auto& written = ungrouped(text.tokens, *operand);
            if (written.kind == expression_kind::argument && text.tokens[written.op].text == "move") return;
            const auto operand_type = code_.type_of(text, *operand);
            if (!operand_type) return;
            // A reference parameter to a type that is not an owner binds a
            // converted temporary, which is what the callee may change.
            const auto parameter_type = parameter && *parameter < callee.parameters.size()
                ? std::optional{callee.parameters[*parameter].type} : std::nullopt;
            const auto bound = parameter_type ? code_.info(*parameter_type).pointee : std::nullopt;
            if (bound && code_.info(*parameter_type).reference && !code_.known().same(*bound, *operand_type) && !owner(*bound)) {
                return;
            }
            const auto pointer = parameter_type && code_.info(*parameter_type).pointer;
            changes_operand(value, owner(*operand_type), how, parameter, pointer, ending_of(*operand),
                            pointed_by(text, written, reader));
        };
        if (!implicit) kills(object, object_value, callee.object, std::nullopt);
        else if (!known && callee.invalidates != invalidation::none) {
            changes_operand(object_value, true, callee.object, std::nullopt, false, site, nullptr);
        }
        for (std::size_t index = 0; index < arguments.size(); ++index) {
            const auto* taken = callee.parameter(index);
            const auto how = taken != nullptr ? std::optional{taken->how} : std::nullopt;
            kills(arguments[index], values[index], how, index);
            // An argument a parameter may change, `inout`, `out` or `move`, or past a pointer to non-const, is written.
            const auto* parameter = taken != nullptr ? &code_.info(taken->type) : nullptr;
            const auto pointer = parameter != nullptr && parameter->pointer && parameter->pointee &&
                !code_.info(*parameter->pointee).is_const;
            if (pointer || (how && changes(*how))) {
                end(reader.state.facts, pointer ? values[index].to : values[index].in, written, false, reader.conditional,
                    ending_of(*arguments[index]));
            }
        }
        // An argument it may change may run no more.
        for (std::size_t index = 0; index < arguments.size(); ++index) {
            const auto* taken = callee.parameter(index);
            if (taken != nullptr && changes(taken->how)) finish(reader.state.facts, values[index].in);
        }
        // An operand it gives a new value keeps none of its borrows.
        if (!reader.conditional) {
            if (callee.reinitializes_object) renew(reader.state.facts, object_value.in);
            for (std::size_t index = 0; index < arguments.size() && index < callee.parameters.size(); ++index) {
                if (callee.parameters[index].reinitializes) renew(reader.state.facts, values[index].in);
            }
        }
        store_in_globals(callee, text, object, object_values, arguments, values, reader);
        // The borrows it stores.
        for (const auto* summarized : summaries) {
            for (const auto& [part, stored_values] : summarized->stored) {
                store(mapped(reader.state.facts, {part}, *summarized, object_values, values),
                      mapped(reader.state.facts, stored_values, *summarized, object_values, values), reader);
            }
        }
        if (!known) {
            // The borrows a Cpp1 callee's body stores into one operand of
            // another's objects, or with no body known here may store.
            const auto at = [&](const body_effect::place& place, bool from) {
                return place_in(reader.state.facts, callee, place, from, text, object, object_values, arguments, values);
            };
            for (const auto& [into, from] : code_.known().effect(callee.function, callee.dispatched).stores) {
                if (into.operand != body_effect::global_operand) store(at(into, false), at(from, true), reader);
            }
        }
        if (!known) {
            for (std::size_t index = 0; index < arguments.size() && index < callee.parameters.size(); ++index) {
                const auto& parameter = callee.parameters[index];
                for (const auto by : parameter.captured_by) {
                    const auto* into = by == parameter_info::captured_by_object ? object_values
                        : by >= 0 && static_cast<std::size_t>(by) < values.size() ? &values[static_cast<std::size_t>(by)]
                                                                                  : nullptr;
                    if (into == nullptr) continue;
                    store(into->in, captured(reader.state.facts, parameter, {values[index], &text, arguments[index]}), reader);
                }
            }
        }
        take_ownership(callee, text, arguments, values,
                       object_values != nullptr ? std::optional{object_values->in} : std::nullopt, reader.state.facts,
                       reader.context, reader.point, reader.statement, reader.conditional,
                       object_values == nullptr && !callee.constructor ? &node : nullptr);
        if (callee.finishes_object || callee.reinitializes_object) finish(reader.state.facts, object_value.in);
        if (read_values != nullptr) *read_values = {object_value, values};
        // What the result refers into. A coroutine's keeps in its frame the
        // objects its object and reference parameters bind, which it reads
        // when it runs, and what the others refer into.
        if (callee.coroutine) {
            const auto read_by_frame = [](loans objects) {
                for (auto& each : objects) each.frame = true;
                return objects;
            };
            if (object_values != nullptr) add(result.to, read_by_frame(object_value.in));
            for (std::size_t index = 0; index < arguments.size() && index < callee.parameters.size(); ++index) {
                const auto parameter = callee.parameters[index].type;
                if (code_.info(parameter).reference) add(result.to, read_by_frame(values[index].in));
                else add(result.to, stored(parameter, initialized{values[index], &text, arguments[index]}));
            }
            return result;
        }
        // A Cpp2 function's result that keeps what a coroutine's frame does.
        const auto framed = std::ranges::any_of(summaries, [](const summary* each) {
            return std::ranges::any_of(each->result.to, &loan::frame);
        });
        if (callee.result == result_borrow::nothing || (!viewing && !framed)) return result;
        if (known) {
            for (const auto* summarized : summaries) {
                if (glvalue) add(result.in, mapped(reader.state.facts, summarized->result.in, *summarized, &object_value, values));
                add(result.to, mapped(reader.state.facts, summarized->result.to, *summarized, &object_value, values));
            }
            return result;
        }
        // A Cpp1 callee's result that only erases a type that may refer, as
        // a `std::function` or `std::any`, holds the borrows its body says.
        const auto erased = !glvalue && type && !code_.info(*type).refers && !borrow(*type);
        const auto address = callee.result == result_borrow::addresses ||
            (callee.result == result_borrow::derived && (glvalue || (type && code_.info(*type).pointer)));
        const auto origin = origin_of(code_.known(), callee);
        // A borrowed operand: what its contents are, an owner's or what a
        // borrow refers into; an element of a holder refers into what it holds.
        // A result that the callee's body reaches `depth` pointers past the
        // operand's object (past its pointer argument's), in its member
        // `path`, is in what that owns as many owners deep, the first of
        // them element `index`; one in an owner or in a place not known
        // exactly, at least one owner deep.
        const auto borrowed = [&](std::optional<type_ref> operand_type, const referents& value, bool same,
                                  const body_effect::place& at, std::string_view index = {}) {
            auto from = loans{};
            auto also = loans{};
            if (same) {
                from = glvalue ? value.in : value.to;
                if (glvalue) also = value.to;
            }
            // What an operand only holds copies of, its types erased, refers into what its borrows do.
            else if (erased && operand_type && code_.info(*operand_type).may_refer && !code_.info(*operand_type).refers) {
                from = value.to;
            }
            else {
                const auto pointee = operand_type ? code_.info(*operand_type).pointee : std::nullopt;
                const auto pointer = operand_type && code_.info(*operand_type).pointer;
                const auto through = pointer && pointee && owner(*pointee);
                const auto refers = !through && operand_type &&
                    ((at.borrows && owner(*operand_type)) || borrow(*operand_type) || (!owner(*operand_type) && code_.info(*operand_type).may_refer));
                from = through || refers ? value.to : value.in;
                // A pointer converted to point to another type points to an object placed in that storage.
                const auto result_pointee = type && code_.info(*type).pointer ? code_.info(*type).pointee : std::nullopt;
                if (refers && pointer && pointee && result_pointee && !code_.known().same(*pointee, *result_pointee)) {
                    for (auto& each : from) each.placed = true;
                }
                if (!refers) {
                    // The first level is what the operand, or what it points to, owns: a handle's object.
                    const auto* holder = through ? &code_.info(*pointee) : operand_type ? &code_.info(*operand_type) : nullptr;
                    from = reached(std::move(from), holder, operand_type && owner(*operand_type), at, through, !address, index);
                }
                if (glvalue && operand_type && !borrow(*operand_type) && type && code_.info(*type).may_refer) also = value.to;
            }
            if (at.assumed) {
                for (auto& each : from) each.kept = each.returned = true;
                for (auto& each : also) each.kept = each.returned = true;
            }
            add(glvalue ? result.in : result.to, from);
            add(result.to, also);
        };
        if ((object != nullptr || implicit) && origin.object && !(erased && origin.object->assumed)) {
            borrowed(object != nullptr ? code_.type_of(text, *object) : std::nullopt, object_value, false, *origin.object, element_index(text, node, &callee));
        }
        for (std::size_t index = 0; index < arguments.size() && index < origin.parameters.size(); ++index) {
            if (!origin.parameters[index] || (erased && origin.parameters[index]->assumed)) continue;
            const auto* parameter = callee.parameter(index);
            const auto bound = parameter != nullptr && parameter->lifetimebound;
            const auto passed = converted(callee, index, text, *arguments[index]);
            const auto operand_type = passed ? passed : code_.type_of(text, *arguments[index]);
            // What the result holds a copy of.
            if (erased && bound && code_.info(*type).erases) {
                add(result.to, stored(*type, initialized{values[index], &text, arguments[index]}));
                continue;
            }
            // A free function returning one of its arguments, as `std::max`.
            const auto same = !callee.object && type && operand_type && code_.known().same(*type, *operand_type);
            borrowed(operand_type, values[index], same || (bound && glvalue), *origin.parameters[index]);
        }
        return result;
    }

    // The objects at `place` of an operand of a call of `callee`, which its
    // body stores borrows into or, `from`, of: with no body known here, only
    // assumed (`loan::stored`).
    [[nodiscard]] auto place_in(const facts& facts, const callee_info& callee, const body_effect::place& place,
                                bool from, const expression_text& text, const expression* object, const referents* object_value,
                                const std::vector<const expression*>& arguments,
                                const std::vector<referents>& values) const -> loans {
        const auto index = static_cast<std::size_t>(place.operand);
        const auto on_object = place.operand == body_effect::object_operand;
        const auto* operand = on_object ? object : index < arguments.size() ? arguments[index] : nullptr;
        const auto* value = on_object ? object_value : index < values.size() ? &values[index] : nullptr;
        // The object that a constructor makes.
        if (on_object && operand == nullptr && value != nullptr && place.depth == 0) return value->in;
        if (operand == nullptr || value == nullptr) return {};
        const auto passed = on_object ? std::nullopt : converted(callee, index, text, *operand);
        const auto type = passed ? passed : code_.type_of(text, *operand);
        const auto held = [&] { return values_of(facts, value->to, static_cast<std::uint8_t>(place.depth - 1)); };
        auto result = loans{};
        if (!type) {
            if (place.depth > 0 && closure(text, *operand)) result = held();
        }
        // What a `std::function` or `std::any` owns is a copy of a value
        // of a type it does not name, which refers into what its borrows do.
        else if (from && place.depth > 0 && code_.info(*type).erases) result = held();
        else result = objects_at(facts, *type, *value, place.depth, place.borrows);
        for (auto& each : result) {
            if (from && place.assumed) each.kept = each.stored = true;
        }
        return result;
    }

    // What the body of `callee` does to namespace-scope and static objects:
    // takes away what is stored in some, and stores borrows of its operands.
    auto store_in_globals(const callee_info& callee, const expression_text& text,
                          const expression* object, const referents* object_value,
                          const std::vector<const expression*>& arguments, const std::vector<referents>& values,
                          reading& reader) -> void {
        if (!escaping_store_) return;
        const auto effect = code_.known().effect(callee.function, callee.dispatched);
        if (!reader.conditional) take_escapes(reader.state.facts, effect.clears);
        for (const auto& [into, from] : effect.stores) {
            if (into.operand != body_effect::global_operand) continue;
            store({loan{&global_object, into.path, into.depth}},
                  place_in(reader.state.facts, callee, from, true, text, object, object_value, arguments, values), reader);
        }
    }

    // What a body reaches at `place` in the objects `values`, of the type
    // `holder`, or with `through`, that a pointer to it points to: a place
    // in an owner (`owns`) or not known exactly is at least one owner deep,
    // the first of them element `index`.
    [[nodiscard]] static auto reached(loans values, const type_info* holder, bool owns, const body_effect::place& place,
                                      bool through, bool position, std::string_view index = {}) -> loans {
        if (!through && !place.path.empty()) values = member_of(values, place.path);
        const auto depth = place.depth - (through ? 1 : 0);
        const auto levels = through || !place.known || owns ? std::max(1, depth) : depth;
        const auto handle = holder != nullptr && holder->handle;
        for (auto count = 0; count < levels; ++count) {
            values = owned(values, position, count == 0 ? index : "", count == 0 && handle);
        }
        return values;
    }

    // What `this` refers into: the object, and what its borrows refer into.
    static auto this_value() -> referents {
        return {{loan{&this_object, "", 0}}, {loan{&this_object, "", 0, false, 1}}};
    }

    // Stores borrows that refer into `values` into the objects that `parts`
    // are in: a followed local's own, or in a summary a parameter's or the
    // object's. A local holds no borrow of itself.
    auto store(const loans& parts, loans values, reading& reader) -> void {
        // What a temporary holds ends with it.
        if (std::ranges::any_of(parts, [&](const loan& part) { return !of_temporary(part); })) {
            values = outliving(values, reader.statement, reader.context);
        }
        if (values.empty()) return;
        report_escape(parts, values, reader);
        for (const auto& part : parts) {
            if (summary_ != nullptr && summarized(part)) {
                auto kept = loans{};
                std::ranges::copy_if(values, std::back_inserter(kept), [&](const loan& value) { return summarized(value); });
                add_stored(part, kept);
            }
            const auto* local = reader.state.facts.locals.find(part.root);
            if (part.referent || local == nullptr || !(local->borrow || local->holder)) continue;
            auto own = values;
            std::erase_if(own, [&](const loan& value) { return value.root == part.root; });
            if (!own.empty()) add(reader.state.facts.locals.edit(part.root).held, own);
        }
    }

    // The summarized function stores borrows that refer into `values` into `part`.
    auto add_stored(const loan& part, const loans& values) -> void {
        const auto found = std::ranges::find(summary_->stored, part, &std::pair<loan, loans>::first);
        if (found != summary_->stored.end()) add(found->second, values);
        else if (!values.empty()) summary_->stored.emplace_back(part, values);
    }

    // Whether `entry` is a named return value.
    static auto named_return(const scope_model::entry& entry) -> bool {
        const auto* form = entry.declaring_statement != nullptr
            ? std::get_if<statement::declaration_form>(&entry.declaring_statement->form) : nullptr;
        return form != nullptr && form->declaration && form->declaration->is_named_return;
    }

    // Whether `value` is in an object that ends when the function returns:
    // a local other than a `static` one or a named return value, or a
    // parameter that is not a reference, which the function takes by value;
    // or in what one owns, other than through a smart pointer, which may
    // move or share what it owns out of the function.
    [[nodiscard]] auto ends_with_function(const loan& value, const facts& facts) const -> bool {
        if (value.root == &this_object || value.referent > 0 || !facts.locals.contains(value.root)) return false;
        const auto& entry = *value.root;
        if (entry.is_static_or_alias || entry.declared_capture != nullptr || named_return(entry)) return false;
        const auto type = code_.declared_type(entry);
        return type && !code_.info(*type).reference && !(value.level > 0 && code_.info(*type).handle);
    }

    // Whether a borrow stored into `part` outlives the function: in its
    // object, in what a parameter's or capture's value refers into, in a
    // caller's object that an `out` or reference parameter of the function
    // names, in a named return value, or in a `static` or namespace-scope
    // object.
    [[nodiscard]] auto outlives_function(const loan& part, const facts& facts) const -> bool {
        if (part.root == &this_object || part.root == &global_object || part.referent > 0) return true;
        const auto& entry = *part.root;
        if (!facts.locals.contains(part.root)) return entry.kind == scope_model::entry_kind::object;
        if (entry.is_static_or_alias || named_return(entry)) return true;
        if (function_ == nullptr || entry.declared_parameter == nullptr ||
            std::ranges::none_of(function_->parameters, [&](const parameter& value) { return &value == entry.declared_parameter; })) {
            return false;
        }
        const auto type = code_.declared_type(entry);
        return entry.declared_parameter->passing == passing_style::out || (type && code_.info(*type).reference);
    }

    // The name of the object that `part` of `global_object` is in.
    static auto global_name(const loan& part) -> std::string { return part.path.substr(0, part.path.find_first_of("./[")); }

    // `part`, when it is in a namespace-scope object, as a part of
    // `global_object`, which a body known by its Cpp1 form names.
    static auto by_name(loan part, const facts& facts) -> loan {
        if (part.root == &this_object || part.root == &global_object || facts.locals.contains(part.root)) return part;
        const auto& name = part.root->name;
        const auto unqualified = name.substr(name.rfind(':') + 1);
        part.path = part.path.empty() ? unqualified : unqualified + "." + part.path;
        part.root = &global_object;
        return part;
    }

    // The name of what `part` is in, for a message.
    static auto place_name(const loan& part) -> std::string {
        if (part.root == &this_object) return "this";
        if (part.root == &global_object) {
            const auto name = global_name(part);
            return name.empty() ? "a namespace-scope or static object" : name;
        }
        return part.referent > 0 ? "what " + part.root->name + " refers to" : part.root->name;
    }

    // The hint of an `escaping-borrow` of a closure, which can capture a copy.
    static auto capture_hint(const loan& value) -> std::string {
        switch (value.captured) {
        case loan::capture::none: return "";
        case loan::capture::address: return ", or capture one ('x$' rather than 'x&$')";
        case loan::capture::view: return ", or capture one ('to_owned(x)$' rather than 'x$')";
        case loan::capture::object: return ", or capture one ('this.x$' rather than 'this.x')";
        }
        return "";
    }

    // Records a store of a borrow `values` of an object that ends with the
    // function into `parts` that outlive it, unless `-no-escaping-store`: one
    // still there when the function returns is reported (`escaping-borrow`),
    // or in a summary, one of its operands' borrows in a namespace-scope or
    // static object, is what the function stores there.
    auto report_escape(const loans& parts, const loans& values, const reading& reader) -> void {
        if (!escaping_store_) return;
        auto& facts = reader.state.facts;
        const auto part = std::ranges::find_if(parts, [&](const loan& value) { return outlives_function(value, facts); });
        if (part == parts.end()) return;
        const auto into = by_name(*part, facts);
        const auto keep = [&](const loan& value) {
            auto stored = escape{into, value, reader.statement};
            if (std::ranges::find(facts.escapes, stored) == facts.escapes.end()) facts.escapes.push_back(std::move(stored));
        };
        if (summary_ != nullptr) {
            for (const auto& value : values) {
                if (into.root == &global_object && summarized(value) && !ends_with_function(value, facts)) keep(value);
            }
            return;
        }
        const auto ending = first_shown(values, [&](const loan& found) { return ends_with_function(found, facts); });
        if (ending != values.end()) keep(*ending);
        for (const auto& value : values) {
            if (value.view != nullptr && !ends_with_function(value, facts)) keep(value);
        }
    }

    // A store into `parts` that outlive the function, or into what they
    // own `depth` owners deep, may be taken away by a change there on every
    // path; `assigned`: by an assignment of `parts` whole, which replaces
    // what is stored in them.
    static auto take_escapes(facts& facts, const loans& objects, std::uint8_t depth, bool assigned) -> void {
        std::erase_if(facts.escapes, [&](const escape& each) {
            return std::ranges::any_of(objects, [&](const loan& given) {
                const auto object = by_name(given, facts);
                const auto& part = each.part;
                if (object.root != part.root || object.referent != part.referent || !overlaps(object.path, part.path)) {
                    return false;
                }
                return assigned ? object.level == part.level && object.path.size() <= part.path.size()
                                : depth > 0 && object.level + depth <= part.level + 1;
            });
        });
    }

    // What is stored in the namespace-scope and static objects `names` may be taken away.
    static auto take_escapes(facts& facts, const std::vector<std::string>& names) -> void {
        std::erase_if(facts.escapes, [&](const escape& each) {
            return each.part.root == &global_object && std::ranges::find(names, global_name(each.part)) != names.end();
        });
    }

    // The end of the local `entry` may take away what is stored in
    // namespace-scope and static objects, as a scope guard's destructor does.
    auto take_escapes(facts& facts, const scope_model::entry& entry) const -> void {
        if (facts.escapes.empty()) return;
        const auto type = code_.declared_type(entry);
        if (type && !code_.info(*type).reference) take_escapes(facts, code_.known().cleared_by_end(*type));
    }

    // Reports a returned or thrown value that refers into an object that
    // ends with the function (`escaping-borrow`); with `within`, a thrown
    // value that refers into one declared in that `try` statement, which
    // ends before its handlers run.
    auto report_returned(const expression_text& text, const expression& node, const referents& returned,
                         const reading& reader, std::string_view how = "returned",
                         std::optional<source_span> within = std::nullopt) -> void {
        if (summary_ != nullptr) return;
        const auto type = code_.type_of(text, node);
        // A declared result is initialized from the value, as a `std::string_view` from a string.
        const auto declared = how == "returned" && function_ != nullptr && return_form_of(*function_) == return_form::declared
            ? code_.type_at(cpp2_ref{0, function_->type.span, node_kind::type}) : std::nullopt;
        const auto& facts = reader.state.facts;
        const auto list = declared && is_list(text, node);
        const auto made = declared ? holds(facts, *declared, initializer_of(text, node, returned), std::nullopt) : returned.to;
        const auto& held = list ? made : returned.to;
        if (declared || (type && code_.info(*type).may_refer)) outliving(made, reader.statement, reader.context);
        if (!list && (type ? !code_.info(*type).may_refer && !frame_of(text, node, returned) : !closure(text, node))) return;
        // What a call of the function expression returns is not one that holds the view.
        const auto pointer = copies_view(text, node) || (type && code_.info(*type).pointee);
        if (!within && !pointer) report_view_captures(held, facts, reader.statement, reader.context);
        const auto value = first_shown(held, [&](const loan& found) {
            return ends_with_function(found, facts) &&
                (!within || (within->begin <= found.root->span.begin && found.root->span.end <= within->end));
        });
        if (value == held.end() || !first_report(value->root, reader.statement, escaping_borrow_code, reader.context)) {
            return;
        }
        const auto ends = within ? ", declared in the enclosing try block, which ends before its handlers run - "
                                 : ", which ends with the function - ";
        reader.context.diagnostics->push_back({escaping_borrow_code, severity_of(*value), reader.statement,
            "the " + std::string{how} + " value refers into " + value->root->name + ends +
            (how == "thrown" ? "throw" : "return") + " a copy of what it refers to" + capture_hint(*value) + kept_hint(*value)});
    }

    // Reports a reference that `-> forward T`, `-> forward_ref _` or, for `p*`,
    // `-> forward _` returns to an object that ends with the function, as `p*`
    // for a `p` assigned `x&`. The translator reports one that it can tell
    // without the flow of the function.
    auto report_returned_reference(const expression_text& text, const expression& node, const referents& returned,
                                   const reading& reader) -> void {
        if (summary_ != nullptr || function_ == nullptr) return;
        const auto form = return_form_of(*function_);
        const auto& value_node = ungrouped(text.tokens, node);
        const auto dereference = value_node.kind == expression_kind::postfix && text.tokens[value_node.op].text == "*";
        if (form != return_form::declared_forwarding && form != return_form::deduced_forwarding_ref &&
            !(form == return_form::deduced_forwarding && dereference)) {
            return;
        }
        const auto value = first_shown(returned.in, [&](const loan& found) {
            return ends_with_function(found, reader.state.facts);
        });
        const auto asserted = [&] {
            const auto types = known_types{in_.input.program, scopes_};
            return returns_into_function(text, &node, *function_, in_.input.program, scopes_, reader.point, false,
                                         referents_of(*function_, scopes_, types));
        };
        if (value == returned.in.end() || (form == return_form::deduced_forwarding && asserted()) ||
            !first_report(value->root, reader.statement, escaping_borrow_code, reader.context)) {
            return;
        }
        reader.context.diagnostics->push_back({escaping_borrow_code, severity_of(*value), reader.statement,
            "the returned reference refers into " + value->root->name +
            ", which ends with the function - return a value, as '-> T'" + kept_hint(*value)});
    }

    // Whether a summary can name `value` to its callers: a loan of a
    // parameter, a capture or the object.
    [[nodiscard]] auto summarized(const loan& value) const -> bool {
        return value.root == &this_object || std::ranges::find(summary_->parameters, value.root) != summary_->parameters.end() ||
            std::ranges::find(summary_->captures, value.root) != summary_->captures.end();
    }

    // The root of the loans of the temporary that `written`, a prvalue, makes, or null.
    auto temporary_at(const expression_text& text, const expression& written) -> const scope_model::entry* {
        const auto& node = ungrouped(text.tokens, written);
        const auto type = code_.type_of(text, written);
        if (node.kind == expression_kind::group || !type || code_.info(*type).reference ||
            code_.category_of(text, written) != value_category::prvalue) {
            return nullptr;
        }
        return temporary_of(text, node, *type, false);
    }

    // The root of the loans of a temporary of `type` that `node` is, or with
    // `made` that is made from it to pass it.
    auto temporary_of(const expression_text& text, const expression& node, type_ref type, bool made) -> const scope_model::entry* {
        const auto* root = &temporary_roots_.try_emplace(std::pair{&node, made},
                                                         scope_model::entry{.kind = scope_model::entry_kind::parameter})
                                .first->second;
        const auto& declaration = code_.info(type).declaration;
        temporaries_[root] = {&text, &node, type, !made && declaration && name_of(*declaration).ends_with("shared_ptr") &&
                                                      !makes_shared(text, node), made};
        return root;
    }

    // Whether `node` makes a `std::shared_ptr` that no other shares:
    // `std::make_shared`, `std::allocate_shared` or `shared.new`.
    [[nodiscard]] auto makes_shared(const expression_text& text, const expression& node) const -> bool {
        const auto callee = code_.callee_of(text, node);
        if (!callee) return false;
        const auto name = name_of(callee->function);
        return name == "std::make_shared" || name == "std::allocate_shared" ||
            (name.starts_with(cpp2_qualifier) && name.ends_with("::cpp2_new"));
    }

    [[nodiscard]] auto of_temporary(const loan& value) const -> bool { return temporaries_.contains(value.root); }

    // `values` without those in the temporaries that `nodes` make.
    [[nodiscard]] auto without(loans values, const std::vector<const expression*>& nodes) const -> loans {
        std::erase_if(values, [&](const loan& value) {
            const auto found = temporaries_.find(value.root);
            return found != temporaries_.end() && !found->second.made &&
                std::ranges::find(nodes, found->second.node) != nodes.end();
        });
        return values;
    }

    // `values` without those in temporaries.
    [[nodiscard]] auto lasting(loans values) const -> loans {
        std::erase_if(values, [&](const loan& value) { return of_temporary(value); });
        return values;
    }
    [[nodiscard]] auto lasting(const referents& value) const -> referents { return {lasting(value.in), lasting(value.to)}; }

    // `values`, which an object that outlives the statement `at` holds,
    // without those in the temporaries it makes, which are reported
    // (`dangling-view`).
    auto outliving(const loans& values, source_span at, const view_context& context) -> loans {
        for (const auto shown : {true, false}) {
            for (const auto& value : values) {
                const auto found = value.kept != shown ? temporaries_.find(value.root) : temporaries_.end();
                if (found == temporaries_.end()) continue;
                const auto& [text, node, type, shares, made] = found->second;
                if (shares && value.level > 0) continue;
                const auto span = source_span{token_at(*text, node->first, at).begin, token_at(*text, node->last - 1, at).end};
                if (!first_report(value.root, span, dangling_view_code, context)) continue;
                context.diagnostics->push_back({dangling_view_code, severity_of(value), span,
                    "this expression makes a temporary " + code_.info(type).cpp2 +
                        ", which this view or pointer would outlive - store it in a local first" + kept_hint(value)});
            }
        }
        return lasting(values);
    }

    // Whether a reference initialized from `written` extends the lifetime of
    // the temporary it is in: a prvalue, or a data member of one.
    [[nodiscard]] auto extended(const expression_text& text, const expression& written) const -> bool {
        const auto& node = ungrouped(text.tokens, written);
        if (code_.category_of(text, node) == value_category::prvalue) return true;
        return node.kind == expression_kind::member && node.children.size() == 2 && text.tokens[node.op].text == "." &&
            extended(text, node.children.front());
    }

    // The value of a list `(a, b)`, which initializes a borrow that refers
    // into what its items do, or of a single value; and each item's.
    auto read_list(const expression_text& text, const expression& written, reading& reader,
                   std::vector<referents>& items) -> referents {
        const auto& node = ungrouped(text.tokens, written);
        if (node.kind != expression_kind::group) {
            items.push_back(read(text, node, reader));
            return items.back();
        }
        auto result = referents{};
        for (const auto& child : node.children) {
            items.push_back(read(text, child, reader));
            add(result.to, items.back().to);
        }
        list_items_[&node] = items;
        return result;
    }

    // `value`, of `written`, just read, as an initializer: with the items of a list.
    [[nodiscard]] auto initializer_of(const expression_text& text, const expression& written, const referents& value) const
        -> initialized {
        const auto found = list_items_.find(&ungrouped(text.tokens, written));
        return {value, &text, &written, found != list_items_.end() ? found->second : std::vector{value}};
    }
    [[nodiscard]] static auto is_list(const expression_text& text, const expression& written) -> bool {
        const auto& node = ungrouped(text.tokens, written);
        return node.kind == expression_kind::group && is_list_group(text.tokens, node);
    }

    // What `node` refers into, reporting the uses of borrows that are not
    // valid and recording the invalidations it makes, in evaluation order. A
    // prvalue is in a temporary.
    auto read(const expression_text& text, const expression& written, reading& reader, bool writes = false)
        -> referents {
        auto result = read_value(text, written, reader, writes);
        if (summary_ == nullptr && result.in.empty()) {
            if (const auto* made = temporary_at(text, written)) result.in = {loan{made, "", 0}};
        }
        return result;
    }

    auto read_value(const expression_text& text, const expression& written, reading& reader, bool writes) -> referents {
        const auto& node = ungrouped(text.tokens, written);
        const auto part = std::exchange(reader.part, use::whole);
        const auto naming = std::exchange(reader.naming, false);
        auto result = referents{};
        const auto children = [&](std::size_t from, bool conditional) {
            const auto outer = reader.conditional;
            for (auto index = from; index < node.children.size(); ++index) {
                reader.conditional = outer || (conditional && index > from);
                read(text, node.children[index], reader);
            }
            reader.conditional = outer;
        };
        switch (node.kind) {
        case expression_kind::name: {
            const auto value = read_name(text, node, reader, writes, part);
            // What runs moves with its value.
            if (!naming && !writes && part == use::whole && &node != reader.assigned) finish(reader.state.facts, value.in);
            return value;
        }
        case expression_kind::literal: {
            for (auto index = node.first; index < node.last; ++index) {
                if (text.tokens[index].kind != expression_token_kind::string) continue;
                for (const auto& nested : interpolated_texts(text, index)) {
                    for (const auto& child : nested.root.children) read(nested, child, reader);
                }
            }
            return result;
        }
        case expression_kind::group: {
            auto items = std::vector<referents>{};
            return read_list(text, node, reader, items);
        }
        case expression_kind::argument: {
            if (node.children.empty()) return result;
            const auto& keyword = text.tokens[node.op].text;
            result = read(text, node.children.front(), reader, keyword == "out");
            // `copy x` is a new value, which holds what `x` does.
            if (keyword == "copy") {
                const auto type = code_.type_of(text, node.children.front());
                return {{}, type ? holds(reader.state.facts, *type, initialized{result, &text, &node.children.front(), {result}},
                                         std::nullopt) : result.to};
            }
            // `move x` moves what `x` owns away, ending no lifetime; a smart pointer's object stays.
            const auto type = keyword == "move" ? code_.type_of(text, node.children.front()) : std::nullopt;
            if (keyword == "move" && !(type && code_.info(*type).handle)) {
                end(reader.state.facts, result.in, 1, false, reader.conditional,
                    std::make_shared<const ending>(ending{token_at(text, node.first, reader.statement),
                                                          typed_detail::written(text, node), spelled(text, node.children.front()),
                                                          true, false}),
                    nullptr, false);
            }
            return result;
        }
        case expression_kind::typed_value: {
            if (node.children.size() < 2) return result;
            auto items = std::vector<referents>{};
            const auto value = read_list(text, node.children.back(), reader, items);
            const auto made = code_.type_of(text, node);
            const auto callee = code_.callee_of(text, node);
            if (made) {
                result.to = holds(reader.state.facts, *made, initialized{value, &text, &node.children.back(), items},
                                  callee);
            }
            if (callee) {
                take_ownership(*callee, text, items_of(text, node.children.back()), items, std::nullopt,
                               reader.state.facts, reader.context, reader.point, reader.statement, reader.conditional);
            }
            return result;
        }
        case expression_kind::binary: {
            const auto& op = node.children.size() == 2 ? text.tokens[node.children[0].last].text : std::string{};
            if (is_logical_operator(op)) {
                children(0, true);
                return result;
            }
            break;
        }
        case expression_kind::pattern_test: {
            const auto& subject = node.children.front();
            reader.naming = true;
            const auto value = read(text, subject, reader);
            const auto parts = inspect_alternative_of(text.tokens, node.children.back());
            for (const auto* pattern : parts.patterns) read(text, *pattern, reader);
            const auto binds = [&](const expression* name) {
                if (name == nullptr) return;
                for (const auto& binding : tested_) {
                    if (binding.name != text.tokens[name->first].text) continue;
                    if (const auto* entry = scopes_.declared_by(binding)) {
                        reader.state.facts.locals.insert(scopes_, *entry) = bound_local(*entry, text, subject, lasting(value));
                    }
                }
            };
            binds(parts.binding);
            if (parts.destructuring != nullptr) {
                for (const auto& name : parts.destructuring->children) binds(&name);
            }
            return result;
        }
        case expression_kind::inspect: return read_inspect(text, node, reader);
        case expression_kind::alternative:
        case expression_kind::comprehension:
        case expression_kind::conditional:
        case expression_kind::fold:
            children(0, true);
            return result;
        case expression_kind::requires_expression:
        case expression_kind::parameter:
        case expression_kind::requirement:
            return result;
        default: break;
        }
        const auto callee = code_.callee_of(text, node);
        // `T(x)` that converts `x` to a class marked `gsl::Pointer` by a
        // conversion function, as `std::string_view(s)`, whose `T` has the
        // type made, is a borrow made from one value, which refers into what
        // it does, or views an owner's data. `T(a, b)` that runs no
        // constructor, of an aggregate, holds what its items refer into, as
        // `t: T = (a, b)` does.
        if (!callee && node.kind == expression_kind::call && node.children.size() >= 2) {
            const auto made = code_.type_of(text, node);
            const auto named = code_.type_of(text, node.children.front());
            if (made && named && code_.known().same(*named, *made) && code_.info(*made).may_refer &&
                node.children.size() - 1 <= code_.info(*made).elements.size()) {
                auto items = std::vector<referents>{};
                auto nodes = std::vector<const expression*>{};
                for (std::size_t index = 1; index < node.children.size(); ++index) {
                    items.push_back(read(text, node.children[index], reader));
                    nodes.push_back(&node.children[index]);
                }
                result.to = aggregated(reader.state.facts, *made, text, nodes, items)
                                .value_or(items.size() == 1 ? items.front().to : loans{});
                return result;
            }
            if (made && code_.info(*made).attribute == gsl_category::pointer && (!named || code_.known().same(*named, *made))) {
                result.to = stored(*made, initialized{read(text, node.children[1], reader), &text, &node.children[1]});
                return result;
            }
        }
        if (callee && callee->constructor) {
            // `T(args)`: a borrow constructed from one value refers into what it does.
            auto values = std::vector<referents>{};
            auto arguments = std::vector<const expression*>{};
            for (std::size_t index = 1; index < node.children.size(); ++index) {
                auto value = read(text, node.children[index], reader);
                values.push_back(as_parameter(reader.state.facts, *callee, index - 1, std::move(value), text,
                                              node.children[index]));
                arguments.push_back(&node.children[index]);
            }
            take_ownership(*callee, text, arguments, values, std::nullopt, reader.state.facts, reader.context,
                           reader.point, reader.statement, reader.conditional);
            store_in_globals(*callee, text, nullptr, nullptr, arguments, values, reader);
            const auto made = code_.type_of(text, node);
            if (!made) return result;
            if (auto marked = captured(reader.state.facts, *callee, text, arguments, values)) {
                result.to = std::move(*marked);
                return result;
            }
            if (auto exact = constructed(reader.state.facts, *made, *callee, values)) {
                result.to = std::move(*exact);
                return result;
            }
            if (node.children.size() == 2) {
                result.to = stored_by(*made, initialized{values.front(), &text, &node.children[1]}, callee);
            }
            else if (borrow(*made) || code_.info(*made).erases) {
                for (std::size_t index = 0; index < values.size(); ++index) {
                    add(result.to, code_.info(*made).erases ? stored(*made, initialized{values[index], &text, arguments[index]})
                                                            : values[index].to);
                }
            }
            if (code_.info(*made).may_refer) add(result.to, kept(callee, values));
            return result;
        }
        if (node.kind == expression_kind::assignment && node.children.size() == 2) {
            return read_assignment(text, node, callee, reader);
        }
        if (callee && node.kind != expression_kind::member) {
            return read_call(text, node, *callee, reader);
        }
        switch (node.kind) {
        case expression_kind::member: {
            if (node.children.size() != 2 || text.tokens[node.op].text != ".") break;
            const auto type = code_.type_of(text, node);
            const auto refers = type && (code_.info(*type).may_refer || borrow(*type));
            reader.part = refers ? use::whole : use::field;
            reader.naming = true;
            const auto object = read(text, node.children.front(), reader, writes);
            const auto& member = node.children.back();
            result.in = member_of(object.in, spelled(text, member));
            if (refers) result.to = object.to;
            return result;
        }
        case expression_kind::postfix: {
            if (node.children.size() != 1) break;
            const auto& op = text.tokens[node.op].text;
            const auto changes = op == "++" || op == "--";
            reader.naming = op == "&" || changes;
            const auto operand = read(text, node.children.front(), reader, writes && op == "*");
            if (changes) write(operand.in, text, node, node.children.front(), reader);
            if (op == "&") result.to = operand.in;
            else if (op == "*") {
                result.in = operand.to;
                const auto type = code_.type_of(text, node);
                if (type && (code_.info(*type).may_refer || borrow(*type))) result.to = values_of(reader.state.facts, result.in);
                return result;
            }
            return result;
        }
        case expression_kind::subscript: {
            if (node.children.empty()) break;
            const auto type = code_.type_of(text, node.children.front());
            reader.naming = !(type && code_.info(*type).pointer);
            const auto operand = read(text, node.children.front(), reader, writes);
            children(1, false);
            result.in = type && code_.info(*type).pointer ? operand.to : operand.in;
            return result;
        }
        case expression_kind::is_as:
            if (node.children.empty()) break;
            result = read(text, node.children.front(), reader);
            result.in.clear();
            return result;
        default: break;
        }
        // Pointer arithmetic refers into what its pointer operand does.
        const auto type = code_.type_of(text, node);
        const auto pointer = type && code_.info(*type).pointer;
        for (const auto& child : node.children) {
            const auto value = read(text, child, reader);
            const auto child_type = code_.type_of(text, child);
            if (pointer && child_type && code_.info(*child_type).pointer) add(result.to, value.to);
        }
        return result;
    }

    // An inspect: its subject, then of each alternative the patterns, guard
    // and value, where the names it binds refer into the subject. The result
    // refers into what the values do.
    auto read_inspect(const expression_text& text, const expression& node, reading& reader) -> referents {
        const auto& subject = node.children.front();
        reader.naming = true;
        const auto value = read(text, subject, reader);
        const auto type = code_.type_of(text, node);
        const auto category = code_.category_of(text, node);
        const auto glvalue = category && *category != value_category::prvalue;
        auto result = referents{};
        const auto outer = std::exchange(reader.conditional, true);
        for (const auto& child : node.children) {
            if (child.kind != expression_kind::alternative) continue;
            const auto parts = inspect_alternative_of(text.tokens, child);
            for (const auto* pattern : parts.patterns) read(text, *pattern, reader);
            const auto names = alternative_bindings(text, parts, scopes_);
            for (const auto* entry : names) {
                reader.state.facts.locals.insert(scopes_, *entry) = bound_local(*entry, text, subject, value);
            }
            if (parts.guard != nullptr) read(text, *parts.guard, reader);
            auto items = std::vector<referents>{};
            const auto chosen = read_list(text, *parts.value, reader, items);
            if (glvalue) add(result.in, chosen.in);
            if (type) add(result.to, stored(*type, initialized{chosen, &text, parts.value}));
            for (const auto* entry : names) reader.state.facts.locals.erase(entry);
        }
        reader.conditional = outer;
        return result;
    }

    // The names that `statement`, a declaration or a destructuring, declares.
    [[nodiscard]] auto declared_names(const statement& statement) const -> std::vector<const scope_model::entry*> {
        auto result = std::vector<const scope_model::entry*>{};
        const auto declares = [&](const scope_model::entry* entry) {
            if (entry != nullptr) result.push_back(entry);
        };
        if (const auto* form = std::get_if<statement::destructuring_form>(&statement.form)) {
            for (const auto& binding : form->bindings) declares(scopes_.declared_by(binding));
        }
        else declares(scopes_.declared_by(statement));
        return result;
    }

    // The local `entry` that a destructuring `(a, b) := value` declares, or a
    // pattern that binds a temporary, an object of its own whose borrows refer into what those of `value` do.
    [[nodiscard]] auto element_local(const scope_model::entry& entry, const referents& value) const -> view_local {
        auto local = view_local{};
        local.declaration = entry.span;
        local.name = flow::local_name(entry);
        const auto type = code_.declared_type(entry);
        if (!type || code_.info(*type).dependent) return local;
        const auto object = code_.info(*type).reference ? code_.info(*type).pointee : type;
        if (!object) return local;
        local.borrow = borrow(*object);
        local.holder = !local.borrow && code_.info(*object).may_refer;
        if (local.borrow || local.holder) local.held = value.to;
        return local;
    }

    // The local `entry` that a pattern binds to `subject`, whose value is
    // `value`: a reference to the subject, to what the `as` that makes the
    // bound value returns, as a variant's alternative, or to an element of
    // it. A value that `as` converts is an object of its own.
    [[nodiscard]] auto bound_local(const scope_model::entry& entry, const expression_text& text, const expression& subject,
                                   const referents& value) const -> view_local {
        auto local = view_local{};
        local.declaration = entry.span;
        local.name = flow::local_name(entry);
        const auto type = code_.declared_type(entry);
        if (!type || code_.info(*type).dependent) return local;
        local.reference = true;
        local.held = value.in;
        if (const auto callee = code_.callee_at(declared_node(entry))) {
            const auto origin = origin_of(code_.known(), *callee);
            const auto place = origin.parameters.empty() ? std::nullopt : origin.parameters.front();
            const auto subject_type = code_.type_of(text, subject);
            local.held = place ? reached(value.in, subject_type ? &code_.info(*subject_type) : nullptr,
                                         subject_type && owner(*subject_type), *place, false, false)
                               : loans{};
        }
        // The subject is a temporary, or the value is one that `as` converts it to.
        if (local.held.empty()) return element_local(entry, value);
        const auto declared = code_.known().declaration(declared_node(entry), code_.context());
        if (declared && !code_.known().decl(*declared).element.empty()) {
            local.held = member_of(local.held, code_.known().decl(*declared).element);
        }
        const auto object = code_.info(*type).reference ? code_.info(*type).pointee : type;
        if (object && code_.info(*object).may_refer) local.to = value.to;
        return local;
    }

    // `target = value`: the value first, then the target's invalidation or
    // new loans; a part of a followed object, as `h.target = v&`, holds
    // the value's borrows too.
    auto read_assignment(const expression_text& text, const expression& node, const std::optional<callee_info>& callee,
                         reading& reader) -> referents {
        const auto& target = ungrouped(text.tokens, node.children.front());
        const auto& value = node.children.back();
        const auto& op = text.tokens[node.children[0].last].text;
        const auto* entry = target.kind == expression_kind::name ? local_entry(text, target, reader) : nullptr;
        const auto* local = entry != nullptr ? reader.state.facts.locals.find(entry) : nullptr;
        const auto refers = local != nullptr && local->reference && !local->held.empty();
        const auto assigns = op == "=" && entry != nullptr && !refers;
        const auto keep = [&](const loans& parts, const referents& right) {
            const auto type = code_.type_of(text, target);
            if (op == "=" && !reader.conditional) take_escapes(reader.state.facts, parts, 0, true);
            if (op != "=" || !type) return;
            const auto held = holds(reader.state.facts, *type, initializer_of(text, value, right), std::nullopt);
            store(parts, held, reader);
            if (refers) add(reader.state.facts.locals.edit(entry).to, lasting(held));
        };
        auto result = referents{};
        if (callee && !assigns) {
            auto values = call_values{};
            const auto* outer = std::exchange(reader.assigned, op == "=" ? &target : nullptr);
            result = read_call(text, node, *callee, reader, &values);
            reader.assigned = outer;
            if (!values.arguments.empty()) keep(values.object.in, values.arguments.back());
            write(values.object.in, text, node, target, reader);
        }
        else if (assigns) {
            // Assigning a followed local: its own invalidation, then its loans.
            const auto right = read(text, value, reader);
            const auto type = code_.type_of(text, target);
            if (type && owner(*type)) {
                end(reader.state.facts, {loan{entry, "", 0}}, 1, false, reader.conditional,
                    std::make_shared<const ending>(ending{token_at(text, node.first, reader.statement),
                                                          typed_detail::written(text, node), spelled(text, target), false, false}));
            }
            write({loan{entry, "", 0}}, text, node, target, reader);
            assign(entry, text, target, initializer_of(text, value, right), reader);
            if (!reader.conditional) take_escapes(reader.state.facts, {loan{entry, "", 0}}, 0, true);
            if (type) {
                report_escape({loan{entry, "", 0}},
                              holds(reader.state.facts, *type, initializer_of(text, value, right), std::nullopt), reader);
            }
            result.in = {loan{entry, "", 0}};
        }
        else {
            const auto right = read(text, value, reader);
            const auto* outer = std::exchange(reader.assigned, op == "=" ? &target : nullptr);
            const auto left = read(text, target, reader, true);
            reader.assigned = outer;
            keep(left.in, right);
            write(left.in, text, node, target, reader);
            if (entry != nullptr) result.in = {loan{entry, "", 0}};
        }
        return result;
    }

    auto assign(const scope_model::entry* entry, const expression_text& text, const expression& target,
                const initialized& value, reading& reader) -> void {
        const auto* local = reader.state.facts.locals.find(entry);
        if (local == nullptr || !(local->borrow || local->holder)) return;
        const auto type = code_.type_of(text, target);
        if (!type) return;
        auto loans = outliving(frame_of(text, *value.node, value.value) ? value.value.to
                                                                        : holds(reader.state.facts, *type, value, std::nullopt),
                               reader.statement, reader.context);
        auto& changed = reader.state.facts.locals.edit(entry);
        if (reader.conditional) {
            add(changed.held, loans);
            return;
        }
        renew(changed, std::move(loans));
    }

    // `local` has a new value, which refers into `loans`.
    static auto renew(view_local& local, loans loans) -> void {
        local.held = std::move(loans);
        local.state = validity::valid;
        local.ended.reset();
        local.carried.reset();
    }

    // The object that `parts` names, when it is one local, has a new value,
    // which refers into nothing.
    auto renew(facts& facts, const loans& parts) -> void {
        if (parts.size() != 1 || parts.front() != loan{parts.front().root, "", 0}) return;
        const auto* local = facts.locals.find(parts.front().root);
        if (local == nullptr || !(local->borrow || local->holder)) return;
        renew(facts.locals.edit(parts.front().root), {});
        take_escapes(facts, parts, 0, true);
    }

    [[nodiscard]] auto local_entry(const expression_text& text, const expression& node, const reading& reader) const
        -> const scope_model::entry* {
        if (node.last != node.first + 1) return nullptr;
        const auto* entry = name_at(text, node.first, reader.point);
        return entry != nullptr && reader.state.facts.locals.contains(entry) ? entry : nullptr;
    }

    // The namespace-scope or static object that `node` names, one declared
    // in Cpp1 or named with `::`.
    [[nodiscard]] auto global_at(const expression_text& text, const expression& node) const -> loans {
        const auto name = expression_node(text, node);
        const auto declaration = name ? code_.known().declaration(*name, code_.context()) : std::nullopt;
        if (!declaration || !code_.known().decl(*declaration).global) return {};
        auto& entry = in_.globals[*declaration];
        const auto& qualified = code_.known().decl(*declaration).qualified_name;
        entry.name = qualified.substr(qualified.rfind(':') + 1);
        return {loan{&entry, "", 0}};
    }

    auto read_name(const expression_text& text, const expression& node, reading& reader, bool writes, use part)
        -> referents {
        auto result = referents{};
        if (node.last != node.first + 1) {
            result.in = global_at(text, node);
            return result;
        }
        const auto& token = text.tokens[node.first].text;
        if (token == "this") return this_value();
        if (is_function_expression_name(token)) return read_closure(text, node, token, reader);
        const auto* entry = name_at(text, node.first, reader.point);
        if (entry == nullptr) {
            result.in = global_at(text, node);
            return result;
        }
        if (const auto* local = reader.state.facts.locals.find(entry)) {
            // A use of a holder's borrows, or of a borrow other than a part that is not one.
            const auto uses = local->reference || (local->borrow && part != use::field) ||
                (local->holder && part == use::whole);
            // Writing to a reference is a use of the object it binds.
            const auto needs = uses && (!writes || local->reference);
            if (needs && (local->state != validity::valid ||
                          (local->carried && reader.context.loop_diagnostics != nullptr))) {
                report_use(entry, *local, token_at(text, node.first, reader.statement), reader.context);
            }
            else if (&node != reader.assigned && local->reference) report_referred(*entry, *local, text, node, reader, part);
            if (local->reference) {
                result.in = local->held;
                if (result.in.empty()) result.in.push_back(loan{entry, "", 0});
                result.to = local->to;
            }
            else result.in = {loan{entry, "", 0}};
            if (local->borrow || local->holder) result.to = local->held;
            return result;
        }
        // A data member of the object of a member function, whose borrows
        // refer into what the object's do.
        const auto name = expression_node(text, node);
        const auto declaration = name ? code_.known().declaration(*name, code_.context()) : std::nullopt;
        if (declaration && code_.known().decl(*declaration).field) {
            result.in = {loan{&this_object, token, 0}};
            const auto type = code_.type_of(text, node);
            if (type && (code_.info(*type).may_refer || borrow(*type))) result.to = this_value().to;
            return result;
        }
        if (entry->kind == scope_model::entry_kind::object) result.in = {loan{entry, "", 0}};
        return result;
    }

    // Reports the use `node` of the reference `entry` to a borrow, or to an
    // object with borrows, of a followed local whose borrows are not valid,
    // unless a use of that local is reported.
    auto report_referred(const scope_model::entry& entry, const view_local& local, const expression_text& text,
                         const expression& node, const reading& reader, use part) -> void {
        const auto type = code_.declared_type(entry);
        if (!type) return;
        const auto object = code_.info(*type).reference ? code_.info(*type).pointee : type;
        if (!object || (borrow(*object) ? part == use::field : !code_.info(*object).may_refer || part != use::whole)) return;
        for (const auto& value : local.held) {
            const auto* owner = value.referent == 0 ? reader.state.facts.locals.find(value.root) : nullptr;
            if (owner == nullptr || !(owner->borrow || owner->holder) || owner->state == validity::valid) continue;
            auto referred = *owner;
            referred.name = local.name;
            report_use(value.root, referred, token_at(text, node.first, reader.statement), reader.context);
            return;
        }
    }

    // Whether `node` is a `std::string_view` or `std::span`, a copy of which
    // `to_owned` makes of what it refers to.
    [[nodiscard]] auto copies_view(const expression_text& text, const expression& node) const -> bool {
        const auto type = code_.type_of(text, node);
        const auto declaration = type ? code_.info(*type).declaration : std::nullopt;
        if (!declaration) return false;
        const auto name = name_of(*declaration);
        return name == "std::basic_string_view" || name == "std::span";
    }

    // Reports the captures of a caller's view (`view-capture`) in `values`,
    // which a function expression that outlives the function holds.
    auto report_view_captures(const loans& values, const facts& facts, source_span statement, const view_context& context)
        -> void {
        for (const auto& value : values) {
            if (value.view == nullptr || ends_with_function(value, facts)) continue;
            const auto& text = *value.view;
            const auto& node = *typed_detail::whole(text);
            const auto at = source_span{token_at(text, node.first, statement).begin,
                                        token_at(text, node.last - 1, statement).end};
            if (!first_report(nullptr, at, view_capture_code, context)) continue;
            const auto written = typed_detail::written(text, node);
            context.diagnostics->push_back({view_capture_code, diagnostic_severity::warning, at,
                "this capture copies the view '" + written + "' but not what it refers to, which the caller must keep as "
                "long as the function expression - write 'to_owned(" + written + ")$' to capture a copy of that"});
        }
    }

    static auto mark_captured(loans& values, loan::capture how) -> void {
        for (auto& each : values) {
            if (each.captured == loan::capture::none) each.captured = how;
        }
    }

    // A function expression: its closure's borrows refer into what the
    // values of its captures do, which `closures_` keeps for each capture,
    // then for `this` when its body names it.
    auto read_closure(const expression_text& text, const expression& node, const std::string& name, reading& reader)
        -> referents {
        auto result = referents{};
        const auto* expression = find_function_expression(in_.input.program.function_expressions, name);
        if (expression == nullptr) return result;
        auto& captures = closures_[name];
        captures.resize(expression->captures.size());
        for (std::size_t index = 0; index < expression->captures.size(); ++index) {
            const auto& capture = expression->captures[index];
            if (capture.expression.empty()) continue;
            const auto& tree = capture.expression.tree();
            const auto* whole = typed_detail::whole(tree);
            if (whole == nullptr) continue;
            auto value = read(tree, *whole, reader).to;
            if (const auto& written = ungrouped(tree.tokens, *whole);
                written.kind == expression_kind::postfix && tree.tokens[written.op].text == "&") {
                mark_captured(value, loan::capture::address);
            }
            else if (view_captures_ && summary_ == nullptr && copies_view(tree, *whole)) {
                for (auto& each : value) {
                    if (each.root->declared_parameter != nullptr && !each.kept && !each.returned) each.view = &tree;
                }
            }
            add(captures[index], lasting(value));
            if (copies_view(tree, *whole)) mark_captured(value, loan::capture::view);
            add(result.to, value);
        }
        if (const auto type = code_.type_of(text, node); type && code_.info(*type).captures_this) {
            captures.push_back(this_value().in);
            auto object = captures.back();
            mark_captured(object, loan::capture::object);
            add(result.to, object);
        }
        return result;
    }
};

// An object declared outside functions, whose initializer's temporaries end with it.
auto analyze_object(const ir_declaration& declaration, view_inputs& inputs, context_id context) -> std::vector<diagnostic> {
    auto diagnostics = std::vector<diagnostic>{};
    auto analysis = view_analysis{inputs, context, nullptr};
    auto state = view_analysis::path{};
    analysis.initialize(declaration, state, view_context{&diagnostics});
    return diagnostics;
}

auto analyze_function(const ir_declaration& declaration, view_inputs& inputs, context_id context)
    -> std::vector<diagnostic> {
    const auto& scopes = inputs.input.scopes;
    auto diagnostics = std::vector<diagnostic>{};
    auto analysis = view_analysis{inputs, context, nullptr};
    analysis.set_function(declaration);
    auto walk = view_analysis::walk{analysis, scopes};
    auto state = view_analysis::path{};
    auto run = view_context{&diagnostics};
    analysis.declare_inputs(declaration, state.facts, true);
    if (!declaration.function_statements) {
        analysis.analyze_expression_body(walk, declaration, state, run);
    }
    else {
        auto brace = declaration.span.end;
        if (brace.column > 1) --brace.column;
        walk.analyze_body(declaration.function_statements->statements, state, run, source_span{brace, brace});
    }
    if (inputs.input.options.check_copied_last_use) analysis.report_copies(diagnostics);
    return diagnostics;
}

}  // namespace

}  // namespace cppfrontier::safety_detail

namespace cppfrontier {

auto check_invalidated_view(const check_input& input, std::vector<diagnostic>& diagnostics) -> void {
    using namespace safety_detail;
    if (input.types == nullptr) return;
    const auto& program = input.program;
    const auto names = name_table{program, input.scopes, input.tokens, nullptr};
    auto inputs = view_inputs{input, names};
    ir_detail::visit_declarations(program.declarations, [&](const ir_declaration& declaration) {
        if (declaration.kind != declaration_kind::function) return;
        if (const auto node = declaration_node(declaration)) inputs.functions.emplace(*node, &declaration);
    });
    const auto is_written = [](const ir_declaration& value) {
        const auto object = value.kind == declaration_kind::object && !value.body.empty() && value.alias.empty();
        return (value.kind == declaration_kind::function || object) && !value.is_generated;
    };
    auto found = typed_entities{program}.check_each(*input.types, is_written, [&](const bound_declaration& bound) {
        const auto& declaration = bound.declaration;
        if (declaration.kind == declaration_kind::object) return analyze_object(declaration, inputs, bound.context);
        const auto expression_body = !declaration.function_statements && !declaration.body.empty();
        return expression_body || bound.body ? analyze_function(declaration, inputs, bound.context)
                                             : std::vector<diagnostic>{};
    });
    // `dangling-view` is not optional.
    if (!input.options.check_invalidated_view) {
        std::erase_if(found, [](const diagnostic& value) {
            return value.code != dangling_view_code && value.code != copied_last_use_code;
        });
    }
    diagnostics.insert(diagnostics.end(), std::make_move_iterator(found.begin()), std::make_move_iterator(found.end()));
}

}
