#pragma once

// Dataflow analyses over the structured control flow of a Cpp2 function
// body. `forward_analysis` walks the statements once, splitting a path's
// facts at branches and joining them where the paths meet, and follows each
// way a path leaves: `return`, `break`, `continue`, a throw into a handler,
// a call of a function that does not return, the early exits of `?`, and the
// defer bodies each runs. A client says what the facts are and what each
// statement and text does to them; `local_map` holds a path's facts about
// each local. `backward_analysis` walks the statements backward, finding
// where a local may be used later.

#include <cppfrontier/diagnostic.hpp>
#include <cppfrontier/ir.hpp>
#include <cppfrontier/pipeline.hpp>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <limits>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <tuple>
#include <unordered_map>
#include <utility>
#include <variant>
#include <vector>

#include "cfg.hpp"

namespace cppfrontier::flow {

// The facts of a path about each local, a `Value`, ordered by declaration,
// so that diagnostics are reported in a stable order. A copy shares its
// nodes with the original until either changes: a 16-way trie on the index
// of each local's entry, whose branches keep the marks (`Value::marks()`) of
// the locals under them, so that finding the locals with a mark skips the
// branches without one, and comparing two maps skips the branches they
// share. The branches also keep the earliest declaration of a local with
// mark `Value::ordered_mark`.
template<class Value>
class local_map final {
public:
    [[nodiscard]] auto find(const scope_entry* entry) const -> const Value* {
        const auto* found = item_of(entry);
        return found != nullptr ? &found->state : nullptr;
    }
    [[nodiscard]] auto contains(const scope_entry* entry) const -> bool {
        return item_of(entry) != nullptr;
    }
    [[nodiscard]] auto at(const scope_entry* entry) const -> const Value& {
        const auto* found = find(entry);
        if (found == nullptr) throw std::out_of_range{"local_map::at"};
        return *found;
    }

    // The state of `entry`, which must be in the map, to change; a
    // reference is valid until the map is copied or searched by mark.
    auto edit(const scope_entry* entry) -> Value& {
        auto* found = scopes_ != nullptr ? slot(scopes_->index_of(*entry), false) : nullptr;
        if (found == nullptr) throw std::out_of_range{"local_map::edit"};
        return found->state;
    }

    // The state of `entry` in `scopes`, added if it is not in the map, to change.
    auto insert(const scope_model& scopes, const scope_entry& entry) -> Value& {
        scopes_ = &scopes;
        const auto index = scopes.index_of(entry);
        while (height_ == 0 || index >> (bits * height_) != 0) {
            auto root = std::make_shared<branch>();
            root->height = height_ + 1;
            root->children[0] = std::move(root_);
            root_ = std::move(root);
            ++height_;
        }
        auto* found = slot(index, true);
        found->entry = &entry;
        return found->state;
    }

    auto erase(const scope_entry* entry) -> void {
        if (item_of(entry) == nullptr) return;
        const auto index = scopes_->index_of(*entry);
        auto* node = unique_branch(root_);
        for (auto level = height_; level > 1; --level) {
            node = unique_branch(node->children[digit(index, level)]);
        }
        node->children[digit(index, 1)].reset();
    }

    template<class Function>
    auto for_each(Function&& function) const -> void {
        visit(root_.get(), height_, [](const branch&) { return true; },
              [](const item&) { return true; }, function);
    }

    // The locals with a mark of `marks`, in order.
    [[nodiscard]] auto marked(std::uint8_t marks) const -> std::vector<const scope_entry*> {
        auto result = std::vector<const scope_entry*>{};
        visit(root_.get(), height_,
              [&](const branch& node) { return (summary(node).marks & marks) != 0; },
              [&](const item& value) { return (value.state.marks() & marks) != 0; },
              [&](const scope_entry* entry, const Value&) { result.push_back(entry); });
        return result;
    }

    // The locals marked `Value::ordered_mark` that are declared before
    // `position`, in order.
    [[nodiscard]] auto ordered_before(source_position position) const
        -> std::vector<const scope_entry*> {
        auto result = std::vector<const scope_entry*>{};
        visit(root_.get(), height_,
              [&](const branch& node) {
                  const auto& marks = summary(node);
                  return (marks.marks & Value::ordered_mark) != 0 &&
                      earlier(marks.earliest, position);
              },
              [&](const item& value) {
                  return (value.state.marks() & Value::ordered_mark) != 0 &&
                      earlier(value.state.declaration.begin, position);
              },
              [&](const scope_entry* entry, const Value&) { result.push_back(entry); });
        return result;
    }

    // The locals in either map whose states may differ, in order: the
    // others are in both, with the same state.
    [[nodiscard]] static auto differences(const local_map& first, const local_map& second)
        -> std::vector<const scope_entry*> {
        auto result = std::vector<const scope_entry*>{};
        const auto height = std::max(first.height_, second.height_);
        compare(first.root_.get(), first.height_, second.root_.get(), second.height_, height,
                result);
        return result;
    }

private:
    static constexpr auto bits = 4;
    static constexpr auto width = std::size_t{1} << bits;

    struct item final {
        const scope_entry* entry = nullptr;
        Value state;
    };
    struct marks_summary final {
        std::uint8_t marks = 0;
        // The earliest declaration of a local marked `Value::ordered_mark`.
        source_position earliest{std::numeric_limits<std::uint32_t>::max(),
                                 std::numeric_limits<std::uint32_t>::max()};
    };
    // The children of a branch at height 1 are items, and branches above.
    struct branch final {
        std::array<std::shared_ptr<void>, width> children;
        // The marks under the branch, recomputed when `stale`.
        mutable marks_summary marks;
        mutable bool stale = true;
        int height = 1;
    };

    const scope_model* scopes_ = nullptr;
    std::shared_ptr<void> root_;
    int height_ = 0;

    static auto earlier(source_position left, source_position right) -> bool {
        return left.line != right.line ? left.line < right.line : left.column < right.column;
    }

    static auto digit(std::size_t index, int level) -> std::size_t {
        return (index >> (bits * (level - 1))) & (width - 1);
    }

    static auto summary(const branch& node) -> const marks_summary& {
        if (!node.stale) return node.marks;
        auto result = marks_summary{};
        for (const auto& child : node.children) {
            if (!child) continue;
            if (node.height == 1) {
                const auto& value = static_cast<const item*>(child.get())->state;
                const auto marks = value.marks();
                result.marks |= marks;
                if ((marks & Value::ordered_mark) != 0 &&
                    earlier(value.declaration.begin, result.earliest)) {
                    result.earliest = value.declaration.begin;
                }
            }
            else {
                const auto& below = summary(*static_cast<const branch*>(child.get()));
                result.marks |= below.marks;
                if (earlier(below.earliest, result.earliest)) result.earliest = below.earliest;
            }
        }
        node.marks = result;
        node.stale = false;
        return node.marks;
    }

    // The branch of `node`, copied first if it is shared, and marked stale.
    static auto unique_branch(std::shared_ptr<void>& node) -> branch* {
        if (node.use_count() > 1) {
            node = std::make_shared<branch>(*static_cast<const branch*>(node.get()));
        }
        auto* result = static_cast<branch*>(node.get());
        result->stale = true;
        return result;
    }

    // The item of `index`, unshared, added with `add`, else null when absent.
    auto slot(std::size_t index, bool add) -> item* {
        if (height_ == 0 || index >> (bits * height_) != 0) return nullptr;
        if (!add && item_of_index(index) == nullptr) return nullptr;
        auto* node = unique_branch(root_);
        for (auto level = height_; level > 1; --level) {
            auto& child = node->children[digit(index, level)];
            if (!child) {
                auto created = std::make_shared<branch>();
                created->height = level - 1;
                child = std::move(created);
            }
            node = unique_branch(child);
        }
        auto& leaf = node->children[digit(index, 1)];
        if (!leaf) leaf = std::make_shared<item>();
        else if (leaf.use_count() > 1) {
            leaf = std::make_shared<item>(*static_cast<const item*>(leaf.get()));
        }
        return static_cast<item*>(leaf.get());
    }

    [[nodiscard]] auto item_of_index(std::size_t index) const -> const item* {
        if (height_ == 0 || index >> (bits * height_) != 0) return nullptr;
        const auto* node = static_cast<const branch*>(root_.get());
        for (auto level = height_; level > 1; --level) {
            node = static_cast<const branch*>(node->children[digit(index, level)].get());
            if (node == nullptr) return nullptr;
        }
        return static_cast<const item*>(node->children[digit(index, 1)].get());
    }

    [[nodiscard]] auto item_of(const scope_entry* entry) const -> const item* {
        if (entry == nullptr || scopes_ == nullptr) return nullptr;
        return item_of_index(scopes_->index_of(*entry));
    }

    // Calls `function` on the items under `node`, of height `height`, that
    // `take` accepts, skipping the branches `enter` does not.
    template<class Enter, class Take, class Function>
    static auto visit(const void* node, int height, const Enter& enter, const Take& take,
                      Function&& function) -> void {
        if (node == nullptr) return;
        const auto& value = *static_cast<const branch*>(node);
        if (!enter(value)) return;
        for (const auto& child : value.children) {
            if (!child) continue;
            if (height == 1) {
                const auto& found = *static_cast<const item*>(child.get());
                if (take(found)) function(found.entry, found.state);
            }
            else {
                visit(child.get(), height - 1, enter, take, function);
            }
        }
    }

    // Adds the entries of the items that differ under `first` and `second`,
    // of heights `first_height` and `second_height`, as the nodes of height
    // `height` they stand for: a shorter node is the first child of each
    // level above it.
    static auto compare(const void* first, int first_height, const void* second,
                        int second_height, int height, std::vector<const scope_entry*>& result)
        -> void {
        if (first == second) return;
        if (height == 0) {
            result.push_back(static_cast<const item*>(first != nullptr ? first : second)->entry);
            return;
        }
        const auto child = [&](const void* node, int node_height, std::size_t index)
            -> std::pair<const void*, int> {
            if (node == nullptr) return {nullptr, 0};
            if (node_height < height) return {index == 0 ? node : nullptr, node_height};
            return {static_cast<const branch*>(node)->children[index].get(), height - 1};
        };
        for (auto index = std::size_t{0}; index < width; ++index) {
            const auto [left, left_height] = child(first, first_height, index);
            const auto [right, right_height] = child(second, second_height, index);
            compare(left, left_height, right, right_height, height - 1, result);
        }
    }
};

// One path's facts about the locals where paths meet, and whether it leaves.
template<class Value>
struct path_locals final {
    const local_map<Value>* locals = nullptr;
    bool leaves = false;
};

// A run of the paths to a join with the same state of a local: whether one
// of them leaves, whether one reaches the join, and whether it holds the
// first path that reaches it.
struct join_run final {
    bool leaves = false;
    bool reaches = false;
    bool first = false;
};

template<class Value>
struct joined_locals final {
    local_map<Value> locals;
    // The locals of `before` whose state a path changes, in order.
    std::vector<const scope_entry*> changed;
};

// The facts where `paths`, which split after `before`, meet again. A path
// that leaves does not reach it, unless every path leaves. Each local of
// `before` is merged from each run of paths with the same state of it, in
// order (`merge(result, path, run)`): merging a state again changes nothing,
// so of a run only whether a path leaves, whether one reaches the join and
// whether the first reaching one does count. The runs of each local begin at
// the first path and at each path whose state of it may differ from the path
// before; a local of `before` that no path changes keeps its state.
template<class Value, class Merge>
auto join_locals(const local_map<Value>& before, const std::vector<path_locals<Value>>& paths,
                 const Merge& merge) -> joined_locals<Value> {
    auto result = joined_locals<Value>{before, {}};
    const auto all_leave = std::all_of(paths.begin(), paths.end(),
                                       [](const path_locals<Value>& path) { return path.leaves; });
    const auto count = paths.size();
    auto leaving = std::vector<std::size_t>(count + 1);
    auto reaching = std::vector<std::size_t>(count + 1);
    auto first = count;
    for (auto index = std::size_t{0}; index < count; ++index) {
        const auto reaches = !paths[index].leaves || all_leave;
        leaving[index + 1] = leaving[index] + (paths[index].leaves ? 1 : 0);
        reaching[index + 1] = reaching[index] + (reaches ? 1 : 0);
        if (reaches && first == count) first = index;
    }
    auto runs = std::unordered_map<const scope_entry*, std::vector<std::size_t>>{};
    for (auto index = std::size_t{0}; index < count; ++index) {
        const auto& previous = index == 0 ? before : *paths[index - 1].locals;
        for (const auto* entry : local_map<Value>::differences(previous, *paths[index].locals)) {
            if (!before.contains(entry)) continue;
            auto& begins = runs[entry];
            if (begins.empty()) begins.push_back(0);
            if (index > 0) begins.push_back(index);
        }
    }
    for (const auto& run : runs) result.changed.push_back(run.first);
    std::ranges::sort(result.changed, std::less<>{});
    for (const auto* symbol : result.changed) {
        const auto& begins = runs.at(symbol);
        for (auto run = std::size_t{0}; run < begins.size(); ++run) {
            const auto begin = begins[run];
            const auto end = run + 1 < begins.size() ? begins[run + 1] : count;
            const auto* found = paths[begin].locals->find(symbol);
            if (found == nullptr) continue;
            merge(result.locals.edit(symbol), *found,
                  join_run{leaving[end] > leaving[begin], reaching[end] > reaching[begin],
                           first >= begin});
        }
    }
    return result;
}

// A path's facts, and whether it leaves.
template<class Facts>
struct path_state final {
    Facts facts;
    // Set after a `return`, `throw`, `break` or `continue`; such a branch does
    // not reach the code after its if.
    bool leaves = false;
};

// How a statement evaluates a text.
enum class text_kind : std::uint8_t {
    statement,    // an expression statement, where `name = value` may construct
    initializer,  // of a value, which a whole name passes on
    binding,      // of an object that a name refers to, as an `inout` statement parameter's
    condition,
    other,
};

// What the analysis of a statement depends on besides the path's facts.
// Contexts are copied into nested statements with changes.
template<class Facts, class Function>
struct walk_context final {
    // Where diagnostics go.
    std::vector<diagnostic>* diagnostics = nullptr;
    // While a loop is analyzed again from the state of its next iteration,
    // or the defers run on a throw: where a client reports what only that
    // shows, as a move carried into the next iteration; `diagnostics` are
    // dropped, since the first pass found them.
    std::vector<diagnostic>* loop_diagnostics = nullptr;
    // Inside a `try` block with handlers: the states in which it may throw,
    // and the number of defer statements registered outside it.
    std::vector<path_state<Facts>>* throws = nullptr;
    std::size_t throw_defers = 0;
    // The innermost such `try` statement, whose locals end before a handler runs.
    source_span try_statement{};
    // In a defer body, the facts where it began to run.
    const Facts* defer_entry = nullptr;
    // The client's data about the function, absent in the contexts that run
    // the defers on a throw and that analyze a loop again.
    const Function* function = nullptr;
};

// How a path returns from a function: it falls off the end of the body,
// returns by `return`, or returns the error of a function declared
// `throws(E)`, which returns no named return value and checks no postcondition.
enum class function_exit : std::uint8_t { end, value, error };

// How an operand `e?` returns early from `declaration`.
[[nodiscard]] inline auto early_exit_of(const declaration_signature& declaration) -> function_exit {
    return declaration.error_type.empty() ? function_exit::value : function_exit::error;
}

// Walks a function body forward for `Client`, which provides:
//
// - `facts`, a path's facts, and `function_data`, its data about the function;
// - `join(before, paths)`: the facts where `paths`, which split after
//   `before`, meet;
// - `declare(facts, entry, loop_depth)`: a local, parameter or binding begins;
// - `evaluate(walk, statement, text, state, context, loop_depth, kind, point)`:
//   `statement` evaluates `text`, which may exit early (`exit_early`);
// - `contract(walk, statement, texts, state, context)`: a contract
//   statement, which may not evaluate its texts;
// - `outcomes(statement, condition, entered, when_true, when_false, context)`:
//   the facts known when an `if` condition evaluated from `entered` is true
//   or false;
// - `branches(before, first, second, span, context)`: the two branches of
//   an `if` reach its end;
// - `close_scope(outer, inner, leaves, context)`: the locals of `inner` not
//   in `outer` leave their scope;
// - `end_locals(outer, inner, context)`: the same on a path whose locals
//   were checked where it left them, or are where the loop's body is closed;
// - `end_path(facts)`: a path ends, by a throw, a call that does not return
//   or an endless loop;
// - `restore(thrown, before)`: a statement that began with `before` throws,
//   leaving `thrown`, first the facts after it;
// - `carry(before, next, context)`: a loop entered with `before` reaches its
//   next iteration with `next`, which changes what needs a second pass;
//   whether one is needed;
// - `leave_loop(path, before)`: a path leaves a loop entered with `before`;
// - `jump(facts, loop_depth, context)`: a `break` or `continue` leaves the
//   locals declared at `loop_depth` or deeper;
// - `leaving(facts, at, exit, context)` and `left(facts, at, exit, returned,
//   context)`: a path returns from the function at `at`, as `exit` says,
//   before and after its defers run, returning the local `returned` by name;
// - `stops(text, point)`: an expression statement calls a function that
//   does not return;
// - `returned_name(text, point)`: the local a `return` statement names whole;
// - `let_else_completes(at, context)`: the `else` block of a let-else, which
//   ends at `at`, may complete normally;
// - `body_completes(at, context)`: a path reaches the end of the body, `at`.
template<class Client>
class forward_analysis final {
public:
    using facts = typename Client::facts;
    using path = path_state<facts>;
    using analysis_context = walk_context<facts, typename Client::function_data>;

    // An operand `e?` returns early by `early_exit`.
    forward_analysis(Client& client, const scope_model& scopes,
                     function_exit early_exit = function_exit::value)
        : client_{client}, scopes_{scopes}, early_exit_{early_exit} {}

    // Analyzes the body `statements` from `state`; a path that reaches its
    // end, `end`, returns.
    auto analyze_body(const statement_list& statements, path& state,
                      const analysis_context& context, source_span end) -> void {
        analyze_statements(statements, state, context, 0, &end);
    }

    // A path that returns from the function at `at`, as `exit` says, after
    // evaluating the returned value, which names `returned_name` whole: the
    // defers run.
    auto leave_function(path& state, source_span at, const analysis_context& context,
                        function_exit exit = function_exit::value,
                        const scope_entry* returned_name = nullptr) -> void {
        client_.leaving(state.facts, at, exit, context);
        run_defers(state, 0, context);
        client_.left(state.facts, at, exit, returned_name, context);
        if (exit == function_exit::error) client_.end_path(state.facts);
        state.leaves = true;
    }

    // A path that may return from the function at `at` while `state` goes on.
    auto exit_early(const path& state, source_span at, const analysis_context& context) -> void {
        auto early = state;
        leave_function(early, at, context, early_exit_);
    }

private:
    // The loop being analyzed: the states at each `break` and `continue` that
    // targets it, which reach the code after the loop and its next iteration.
    struct loop_frame final {
        std::string label;
        // The loop depth of the body: locals declared at this depth or deeper
        // leave their scope at a jump to this loop.
        int depth = 1;
        // The number of defer statements registered outside the loop.
        std::size_t defers = 0;
        std::vector<path> breaks;
        std::vector<path> continues;
    };

    // The paths of one pass over a loop: to its next iteration, and out of it.
    struct loop_paths final {
        path next;
        std::vector<path> exits;
    };

    Client& client_;
    const scope_model& scopes_;
    function_exit early_exit_;
    // The loops enclosing the statement being analyzed, innermost last.
    std::vector<loop_frame> loops_;
    // The defer statements registered in the enclosing blocks, with their
    // loop depths, in order of registration.
    std::vector<std::pair<const statement*, int>> defers_;

    // The state where `paths`, which split after `before`, meet again. A path
    // that leaves does not reach it; when every path leaves, neither does the
    // result, which then merges every path, as the state at the end of the body.
    auto join(const path& before, const std::vector<const path*>& paths) -> path {
        auto result = path{client_.join(before.facts, paths), true};
        if (!paths.empty()) {
            result.leaves = std::all_of(paths.begin(), paths.end(),
                                        [](const path* found) { return found->leaves; });
        }
        return result;
    }

    auto end_path(path& state) -> void {
        state.leaves = true;
        client_.end_path(state.facts);
    }

    auto declare_bindings(path& state, const std::vector<statement::binding>& bindings,
                          int loop_depth) -> void {
        for (const auto& binding : bindings) {
            if (const auto* entry = scopes_.declared_by(binding)) {
                client_.declare(state.facts, *entry, loop_depth);
            }
        }
    }

    auto evaluate(const statement& statement, const parsed_expression& text, path& state,
                  const analysis_context& context, int loop_depth, text_kind kind,
                  scope_point point) -> void {
        client_.evaluate(*this, statement, text, state, context, loop_depth, kind, point);
    }

    // Removes the locals of `inner` that a nested body declared after `outer`.
    auto close_scope(const path& outer, path& inner, const analysis_context& context) -> void {
        client_.close_scope(outer.facts, inner.facts, inner.leaves, context);
    }

    // Analyzes a nested body from `before`.
    auto analyze_branch(const statement_list& statements, const path& before,
                        const analysis_context& context, int loop_depth) -> path {
        auto result = before;
        analyze_statements(statements, result, context, loop_depth);
        close_scope(before, result, context);
        return result;
    }

    // Runs the defer bodies registered after the first `registered`, in reverse
    // order, on a path that leaves their blocks. While one runs, it and the later
    // ones are not registered. A throw from one terminates the program, so it
    // reaches no handler.
    auto run_defers(path& state, std::size_t registered, const analysis_context& context) -> void {
        const auto pending = std::vector(defers_.begin() + static_cast<std::ptrdiff_t>(registered),
                                         defers_.end());
        auto body_context = context;
        body_context.throws = nullptr;
        for (auto index = pending.size(); index-- > 0;) {
            defers_.resize(registered + index);
            const auto& [defer, loop_depth] = pending[index];
            const auto outer = state.facts;
            body_context.defer_entry = &outer;
            state = analyze_branch(defer->template as<statement::block_form>().body, state,
                                   body_context, loop_depth);
        }
        defers_.insert(defers_.end(), pending.begin(), pending.end());
    }

    // Analyzes an iteration of `loop`, the form of `statement`, from `entry`.
    auto analyze_iteration(const statement& statement, const statement::loop_form& loop,
                           path entry, const analysis_context& context, int loop_depth)
        -> loop_paths {
        const auto point = scopes_.at(statement);
        loops_.push_back({loop.label, loop_depth + 1, defers_.size(), {}, {}});
        if (statement.kind == statement_kind::while_statement) {
            evaluate(statement, loop.condition, entry, context, loop_depth + 1, text_kind::other,
                     point);
        }
        auto body = entry;
        if (loop.range_parameter) {
            if (const auto* parameter = scopes_.declared_as(*loop.range_parameter)) {
                client_.declare(body.facts, *parameter, loop_depth + 1);
            }
        }
        declare_bindings(body, loop.bindings, loop_depth + 1);
        const auto entered = body;
        analyze_statements(loop.body, body, context, loop_depth + 1);
        auto frame = std::move(loops_.back());
        loops_.pop_back();
        auto iterated = body;
        client_.end_locals(entered.facts, iterated.facts, context);
        for (auto& path : frame.continues) client_.end_locals(entered.facts, path.facts, context);
        for (auto& path : frame.breaks) client_.end_locals(entry.facts, path.facts, context);
        auto next = std::vector<const path*>{&iterated};
        for (const auto& path : frame.continues) next.push_back(&path);
        auto result = loop_paths{join(iterated, next), std::move(frame.breaks)};
        // A next clause may be an assignment, as an expression statement may.
        evaluate(statement, loop.next, result.next, context, loop_depth + 1, text_kind::statement,
                 point);
        if (statement.kind == statement_kind::do_statement) {
            evaluate(statement, loop.condition, result.next, context, loop_depth + 1,
                     text_kind::other, point);
        }
        client_.end_locals(entry.facts, result.next.facts, context);
        close_scope(entry, body, context);
        // A while loop's condition may end it before its body, and a for loop
        // may have no iteration; a do loop runs its body at least once.
        if (is_endless(statement, loop)) {
            // Only a `break` reaches the code after it.
            if (result.exits.empty()) {
                result.exits.push_back(result.next);
                end_path(result.exits.back());
            }
            return result;
        }
        if (statement.kind != statement_kind::do_statement) {
            result.exits.push_back(std::move(entry));
        }
        result.exits.push_back(result.next);
        return result;
    }

    // A let-else: the `else` block, which ended in `after`, leaves
    // the scope, as a function body that returns a value leaves on every path.
    auto check_let_else(const path& after, const statement_list& body,
                               source_span keyword, const analysis_context& context) -> void {
        if (!after.leaves) client_.let_else_completes(body.empty() ? keyword : body.back()->span, context);
    }

    auto analyze_loop(const statement& statement, const statement::loop_form& loop, path& state,
                      const analysis_context& context, int loop_depth) -> void {
        const auto thrown = context.throws != nullptr ? context.throws->size() : 0;
        auto paths = analyze_iteration(statement, loop, state, context, loop_depth);
        // A second pass, from the paths that reach the loop and its next
        // iteration, finds what the previous iteration carries into it. A
        // pass reaches the state that more passes would, since each name is
        // either set on a path or left as it was, so inside the second pass
        // of an enclosing loop, whose first pass ran this loop's second, one
        // pass is enough.
        if (context.loop_diagnostics == nullptr && !paths.next.leaves &&
            client_.carry(state.facts, paths.next.facts, context)) {
            auto dropped = std::vector<diagnostic>{};
            auto again = analysis_context{&dropped, context.diagnostics,
                                                            context.throws, context.throw_defers};
            paths = analyze_iteration(statement, loop, join(state, {&state, &paths.next}), again,
                                      loop_depth);
        }
        auto exits = std::vector<const path*>{};
        for (const auto& path : paths.exits) exits.push_back(&path);
        auto after = join(state, exits);
        // A path that ends the loop or throws out of it leaves it.
        client_.leave_loop(after.facts, state.facts);
        if (context.throws != nullptr) {
            for (auto index = thrown; index < context.throws->size(); ++index) {
                client_.leave_loop((*context.throws)[index].facts, state.facts);
            }
        }
        state = std::move(after);
    }

    auto analyze_block(const statement& statement, const statement::block_form& block,
                       path& state, const analysis_context& context, int loop_depth,
                       const std::function<void()>& record_throw) -> void {
        // The parameters are locals of the body.
        const auto outer = state;
        for (const auto& parameter : block.parameters) {
            const auto passing = parameter.value.passing;
            evaluate(statement, parameter.initializer, state, context, loop_depth,
                     passing == passing_style::copy || passing == passing_style::move ||
                             passing == passing_style::forward
                         ? text_kind::initializer : text_kind::binding,
                     scopes_.at(parameter));
            if (const auto* entry = scopes_.declared_as(parameter.value)) {
                client_.declare(state.facts, *entry, loop_depth);
            }
        }
        if (!block.parameters.empty()) record_throw();
        // A handler starts from each state in which the try block may
        // throw, which may also reach an enclosing try block.
        auto throws = std::vector<path>{};
        auto body_context = context;
        if (!block.handlers.empty()) {
            body_context.throws = &throws;
            body_context.throw_defers = defers_.size();
            body_context.try_statement = statement.span;
        }
        auto paths = std::vector<path>{};
        paths.push_back(analyze_branch(block.body, state, body_context, loop_depth));
        if (context.throws != nullptr && !block.handlers.empty()) {
            context.throws->insert(context.throws->end(), throws.begin(), throws.end());
        }
        for (auto& path : throws) client_.end_locals(state.facts, path.facts, context);
        auto thrown = std::vector<const path*>{};
        for (const auto& path : throws) thrown.push_back(&path);
        if (thrown.empty()) thrown.push_back(&state);
        const auto throwing = join(state, thrown);
        for (const auto& handler : block.handlers) {
            auto caught = throwing;
            if (const auto* entry = scopes_.declared_as(handler.caught)) {
                client_.declare(caught.facts, *entry, loop_depth);
            }
            paths.push_back(analyze_branch(handler.body, caught, context, loop_depth));
            close_scope(state, paths.back(), context);
        }
        auto reached = std::vector<const path*>{};
        for (const auto& path : paths) reached.push_back(&path);
        state = join(state, reached);
        if (!block.parameters.empty()) close_scope(outer, state, context);
    }

    auto analyze_if(const statement& statement, const statement::if_form& branch, path& state,
                    const analysis_context& context, int loop_depth, scope_point point,
                    const std::function<void()>& record_throw) -> void {
        const auto entered = state;
        evaluate(statement, branch.condition, state, context, loop_depth, text_kind::condition,
                 point);
        record_throw();
        auto bound = state;
        auto otherwise = state;
        client_.outcomes(statement, branch.condition, entered.facts, bound.facts,
                         otherwise.facts, context);
        declare_bindings(bound, branch.bindings, loop_depth);
        auto then_state = analyze_branch(branch.body, bound, context, loop_depth);
        close_scope(state, then_state, context);
        const auto else_state = analyze_branch(branch.else_body, otherwise, context, loop_depth);
        // Branches that both leave meet at no join.
        if (!then_state.leaves || !else_state.leaves) {
            client_.branches(state.facts,
                             then_state.leaves ? else_state.facts : then_state.facts,
                             else_state.leaves ? then_state.facts : else_state.facts,
                             statement.span, context);
        }
        state = join(state, {&then_state, &else_state});
    }

    auto jump(const statement& statement, path& state, const analysis_context& context) -> void {
        if (!loops_.empty()) {
            const auto& label = statement.as<statement::jump_form>().label;
            auto found = std::find_if(loops_.rbegin(), loops_.rend(),
                [&](const loop_frame& frame) { return frame.label == label; });
            if (label.empty() || found == loops_.rend()) found = loops_.rbegin();
            // The defers may analyze loops of their own, which add frames.
            const auto index = static_cast<std::size_t>(loops_.rend() - found) - 1;
            run_defers(state, loops_[index].defers, context);
            auto& target = loops_[index];
            (statement.kind == statement_kind::break_statement ? target.breaks : target.continues)
                .push_back(state);
            client_.jump(state.facts, target.depth, context);
        }
        state.leaves = true;
    }

    // Analyzes `statements` from `state`. With `body_end`, they are a function
    // body, whose end returns.
    auto analyze_statements(const statement_list& statements, path& state,
                            const analysis_context& context, int loop_depth,
                            const source_span* body_end = nullptr) -> void {
        const auto registered = defers_.size();
        // Records, inside a try block, a state in which the current statement
        // may throw: the state now, `restore`d to the state before the
        // statement, or to `from`, and then the defers registered inside the
        // try block run. A path that leaves by an exception is not checked,
        // so their diagnostics are dropped.
        auto before = std::optional<path>{};
        const auto record_throw = [&](const path* from = nullptr) {
            if (context.throws == nullptr) return;
            auto thrown = state;
            thrown.leaves = false;
            client_.restore(thrown.facts, from ? from->facts : before->facts);
            if (defers_.size() > context.throw_defers) {
                auto dropped = std::vector<diagnostic>{};
                const auto unwinding = analysis_context{&dropped,
                    context.loop_diagnostics != nullptr ? context.loop_diagnostics : &dropped};
                run_defers(thrown, context.throw_defers, unwinding);
                thrown.leaves = false;
            }
            context.throws->push_back(std::move(thrown));
        };
        const auto record = std::function<void()>{[&] { record_throw(); }};
        for (const auto& statement_ptr : statements) {
            const auto& statement = *statement_ptr;
            if (context.throws != nullptr) before = state;
            const auto point = scopes_.at(statement);
            // A defer body runs when a path leaves the block.
            if (statement.kind == statement_kind::defer_statement) {
                defers_.emplace_back(&statement, loop_depth);
                continue;
            }
            const auto* declaration_form =
                std::get_if<statement::declaration_form>(&statement.form);
            if (declaration_form && declaration_form->declaration) {
                const auto& declaration = *declaration_form->declaration;
                if (declaration.kind != declaration_kind::object || declaration.is_alias) continue;
                if (!declaration.initializer.empty()) {
                    evaluate(statement, declaration.initializer, state, context, loop_depth,
                             text_kind::initializer, point);
                    record_throw();
                }
                if (declaration_form->is_let_else) {
                    check_let_else(analyze_branch(declaration_form->else_body, state, context,
                                                  loop_depth),
                                   declaration_form->else_body, declaration_form->else_keyword,
                                   context);
                }
                if (const auto* entry = scopes_.declared_by(statement)) {
                    client_.declare(state.facts, *entry, loop_depth);
                }
            }
            else if (const auto* destructuring =
                         std::get_if<statement::destructuring_form>(&statement.form)) {
                evaluate(statement, destructuring->initializer, state, context, loop_depth,
                         text_kind::other, point);
                record_throw();
                if (destructuring->is_let_else) {
                    check_let_else(analyze_branch(destructuring->else_body, state, context,
                                                  loop_depth),
                                   destructuring->else_body, destructuring->else_keyword,
                                   context);
                }
                declare_bindings(state, destructuring->bindings, loop_depth);
            }
            else if (const auto* block = std::get_if<statement::block_form>(&statement.form)) {
                analyze_block(statement, *block, state, context, loop_depth, record);
            }
            else if (const auto* loop = std::get_if<statement::loop_form>(&statement.form)) {
                // A range is evaluated once, before the loop.
                if (statement.kind == statement_kind::for_statement) {
                    evaluate(statement, loop->condition, state, context, loop_depth,
                             text_kind::other, point);
                    record_throw();
                }
                const auto entered = state;
                analyze_loop(statement, *loop, state, context, loop_depth);
                record_throw(&entered);
            }
            else if (const auto* branch = std::get_if<statement::if_form>(&statement.form)) {
                analyze_if(statement, *branch, state, context, loop_depth, point, record);
            }
            else if (statement.kind == statement_kind::expression ||
                     statement.kind == statement_kind::discard_statement) {
                const auto& text = statement.as<statement::expression_form>().text;
                evaluate(statement, text, state, context, loop_depth, text_kind::statement,
                         point);
                record_throw();
                const auto& tokens = text.tree().tokens;
                if ((!tokens.empty() && tokens.front().text == "throw") ||
                    client_.stops(text, point)) {
                    end_path(state);
                }
            }
            else if (statement.kind == statement_kind::break_statement ||
                     statement.kind == statement_kind::continue_statement) {
                jump(statement, state, context);
            }
            else if (const auto* contract =
                         std::get_if<statement::contract_form>(&statement.form)) {
                const auto group = contract->group_expression();
                auto texts = std::vector<const parsed_expression*>{&group, &contract->condition,
                                                                   &contract->message};
                for (const auto& flag : contract->flags) texts.push_back(&flag);
                client_.contract(*this, statement, texts, state, context);
                record_throw();
            }
            else if (statement.kind == statement_kind::return_statement) {
                const auto& text = statement.as<statement::expression_form>().text;
                evaluate(statement, text, state, context, loop_depth, text_kind::initializer,
                         point);
                record_throw();
                leave_function(state, statement.span, context,
                               statement.is_failure ? function_exit::error : function_exit::value,
                               client_.returned_name(text, point));
            }
        }
        if (!state.leaves) {
            if (body_end != nullptr) {
                client_.body_completes(*body_end, context);
                leave_function(state, *body_end, context, function_exit::end);
            }
            else run_defers(state, registered, context);
        }
        defers_.resize(registered);
    }
};

// Walks a function body backward for `Client`, finding whether a local may be
// used on some path after each point: whether it is "live" there. The walk
// begins in the local's scope, so the local outlives each loop it meets, and
// a jump to a loop outside the walk leaves the scope.
//
// A `return`, `throw`, `break`, `continue` or call of a function that does not
// return ends the paths through a list, so the statements after the first are
// never reached. The local is live after a `return` or `throw` only inside a
// `try` body whose handler it is live in, and after a jump to a loop where it
// is live after the loop (`break`) or at the loop's next iteration
// (`continue`). A loop may run again, so a mention in its condition or next
// clause is never the last, and its body is live at its end. An `if`
// condition is live where either branch is, and a `try` body wherever a
// handler is. A defer body runs at every exit of its block, so a local it
// mentions is live throughout the block. A contract may not be evaluated, so
// a mention in one is a use but never the last. A let-else block runs after
// the initializer and leaves the scope.
//
// `Client` provides:
//
// - `text(owner, key, text, point, live, constructed)`: whether the local is
//   live before `text` of the statement `owner`, given `live` after it; the
//   initializer of a declaration of type `constructed` passes its values to
//   a constructor of that type;
// - `returned(key, text, point, live)`: likewise for a returned value, given
//   whether the local is live after the function returns;
// - `uses_found()`: the number of uses the walk has found, which a probe
//   (`probe`) compares;
// - `stops(text, point)`: an expression statement calls a function that does
//   not return;
// - `scanned(statements)`: the indices of the statements of `statements`
//   that may use the local, in order, or null for all;
// - `live_at_end(statements, begin)`: whether the local is used at the end of
//   `statements`, walked from `begin`, besides by a defer body;
// - `enter_range_loop(statement)` and `leave_range_loop()`: they bracket the
//   walk of a range `for` loop's next clause and body, and the latter says
//   whether those use the local otherwise than through the loop's parameter,
//   which refers into the range. Then the local is live before the loop;
//   else the range, evaluated before the loop, is walked given whether the
//   local is live after the loop.
template<class Client>
class backward_analysis final {
public:
    backward_analysis(Client& client, const scope_model& scopes)
        : client_{client}, scopes_{scopes} {}

    // Whether the local is live before the statements of `statements` from
    // `begin`, given `live` after them.
    auto walk_statements(const statement_list& statements, std::size_t begin, bool live)
        -> bool {
        for (const auto index : defers_in(statements)) {
            const auto& defer = *statements[index];
            if (index >= begin && probe(defer.template as<statement::block_form>().body)) {
                return true;
            }
        }
        live = client_.live_at_end(statements, begin) || live;
        const auto end = first_exit(statements);
        if (end < statements.size()) {
            if (end < begin) return live;
            live = walk_statement(*statements[end], live);
        }
        const auto* indices = client_.scanned(statements);
        if (indices == nullptr) {
            for (auto index = end; index-- > begin;) {
                live = walk_statement(*statements[index], live);
            }
            return live;
        }
        for (auto index = indices->rbegin(); index != indices->rend() && *index >= begin; ++index) {
            if (*index < end) live = walk_statement(*statements[*index], live);
        }
        return live;
    }

    // Whether the local is live before `value`, given `live` after it.
    auto walk_statement(const statement& value, bool live) -> bool {
        using enum text_key::part;
        const auto point = scopes_.at(value);
        const auto key = [&](text_key::part which, std::size_t index = 0) {
            return statement_key(value, which, index);
        };
        switch (value.kind) {
        case statement_kind::declaration_statement: {
            const auto& form = value.as<statement::declaration_form>();
            if (!form.declaration) {
                return client_.text(value, key(text), form.text, point, live, nullptr);
            }
            const auto& data = *form.declaration;
            if (data.kind != declaration_kind::object || data.is_alias ||
                data.initializer.empty()) {
                return live;
            }
            if (form.is_let_else) live = walk_statements(form.else_body, 0, live_at_exit_) || live;
            return client_.text(value, key(initializer), data.initializer, point, live,
                                data.type.is_wildcard() ? nullptr : &data.type);
        }
        case statement_kind::destructuring_statement: {
            const auto& form = value.as<statement::destructuring_form>();
            if (form.is_let_else) live = walk_statements(form.else_body, 0, live_at_exit_) || live;
            return client_.text(value, key(initializer), form.initializer, point, live, nullptr);
        }
        case statement_kind::expression:
        case statement_kind::discard_statement:
            return client_.text(value, key(text), value.as<statement::expression_form>().text,
                                point, is_exit(value) ? live_at_exit_ : live, nullptr);
        case statement_kind::return_statement:
            return client_.returned(key(text), value.as<statement::expression_form>().text,
                                    point, live_at_exit_);
        case statement_kind::block:
        case statement_kind::unsafe_block: {
            const auto& form = value.as<statement::block_form>();
            live = walk_statements(form.body, 0, live);
            for (auto index = form.parameters.size(); index-- > 0;) {
                const auto& parameter = form.parameters[index];
                const auto at = scopes_.at(parameter);
                // An `inout` or `out` parameter binds its initializer as an lvalue.
                const auto passing = parameter.value.passing;
                const auto initializer_key = key(text_key::part::parameter, index);
                live = passing == passing_style::inout || passing == passing_style::out
                    ? probe(value, initializer_key, parameter.initializer, at) || live
                    : client_.text(value, initializer_key, parameter.initializer, at, live,
                                   nullptr);
            }
            return live;
        }
        case statement_kind::defer_statement:
            return probe(value.as<statement::block_form>().body) || live;
        case statement_kind::try_statement: {
            const auto& form = value.as<statement::block_form>();
            auto handler_live = false;
            for (const auto& handler : form.handlers) {
                handler_live = walk_statements(handler.body, 0, live) || handler_live;
            }
            const auto saved = std::pair{live_at_exit_, live_at_jump_};
            live_at_exit_ = live_at_exit_ || handler_live;
            live_at_jump_ = live_at_jump_ || handler_live;
            live = walk_statements(form.body, 0, live || handler_live);
            std::tie(live_at_exit_, live_at_jump_) = saved;
            return live;
        }
        case statement_kind::if_statement: {
            const auto& form = value.as<statement::if_form>();
            const auto in_else = walk_statements(form.else_body, 0, live);
            const auto in_then = walk_statements(form.body, 0, live);
            return client_.text(value, key(condition), form.condition, point, in_else || in_then,
                                nullptr);
        }
        case statement_kind::while_statement:
        case statement_kind::do_statement: {
            const auto& form = value.as<statement::loop_form>();
            const auto tested = probe(value, key(condition), form.condition, point);
            const auto stepped = probe(value, key(next), form.next, point);
            return loop_body(form, live) || tested || stepped || live;
        }
        case statement_kind::for_statement: {
            const auto& form = value.as<statement::loop_form>();
            client_.enter_range_loop(value);
            const auto stepped = probe(value, key(next), form.next, point);
            const auto mentioned = loop_body(form, live) || stepped;
            if (client_.leave_range_loop() && mentioned) return true;
            return client_.text(value, key(condition), form.condition, point, live, nullptr);
        }
        case statement_kind::contract_statement: {
            const auto& form = value.as<statement::contract_form>();
            auto mentioned = probe(value, key(message), form.message, point) ||
                probe(value, key(condition), form.condition, point) ||
                probe(value, key(group), form.group_expression(), point);
            for (auto index = std::size_t{0}; !mentioned && index < form.flags.size(); ++index) {
                mentioned = probe(value, key(flag, index), form.flags[index], point);
            }
            return live || mentioned;
        }
        case statement_kind::break_statement:
        case statement_kind::continue_statement: {
            const auto& jump = value.as<statement::jump_form>();
            const auto target = jump.label.empty()
                ? (loops_.empty() ? loops_.end() : loops_.end() - 1)
                : std::ranges::find_if(loops_, [&](const loop_entry& entry) {
                      return entry.label == jump.label &&
                          entry.label_instance == jump.label_instance;
                  });
            if (target == loops_.end()) return live_at_exit_;
            return value.kind == statement_kind::continue_statement
                ? live_at_jump_ : live_at_exit_ || target->live_after;
        }
        case statement_kind::using_declaration:
            break;
        }
        return live;
    }

    // Whether `statements` use the local, as if it were live after every point.
    auto probe(const statement_list& statements) -> bool {
        const auto saved = std::pair{live_at_exit_, live_at_jump_};
        const auto before = client_.uses_found();
        live_at_exit_ = live_at_jump_ = true;
        static_cast<void>(walk_statements(statements, 0, true));
        std::tie(live_at_exit_, live_at_jump_) = saved;
        return client_.uses_found() != before;
    }

    // Whether `text` of the statement `owner` uses the local, as if it were live after it.
    auto probe(const statement& owner, const text_key& key, const parsed_expression& text,
               scope_point point) -> bool {
        const auto before = client_.uses_found();
        static_cast<void>(client_.text(owner, key, text, point, true, nullptr));
        return client_.uses_found() != before;
    }

    // The texts and nested statement lists of `value`, in the order the walk
    // meets them: `on_text(key, text, point, constructed)` for each text, and
    // `on_list(statements)` for each nested list. A declaration of other than an
    // object with an initializer has none.
    template<class Text, class List>
    static auto for_each_text(const scope_model& scopes, const statement& value,
                              const Text& on_text, const List& on_list) -> void {
        using enum text_key::part;
        const auto point = scopes.at(value);
        const auto key = [&](text_key::part which, std::size_t index = 0) {
            return statement_key(value, which, index);
        };
        switch (value.kind) {
        case statement_kind::declaration_statement: {
            const auto& form = value.as<statement::declaration_form>();
            if (!form.declaration) {
                on_text(key(text_key::part::text), form.text, point, nullptr);
                return;
            }
            const auto& data = *form.declaration;
            if (data.kind != declaration_kind::object || data.is_alias ||
                data.initializer.empty()) {
                return;
            }
            if (form.is_let_else) on_list(form.else_body);
            on_text(key(initializer), data.initializer, point,
                    data.type.is_wildcard() ? nullptr : &data.type);
            return;
        }
        case statement_kind::destructuring_statement: {
            const auto& form = value.as<statement::destructuring_form>();
            if (form.is_let_else) on_list(form.else_body);
            on_text(key(initializer), form.initializer, point, nullptr);
            return;
        }
        case statement_kind::expression:
        case statement_kind::discard_statement:
        case statement_kind::return_statement:
            on_text(key(text_key::part::text), value.as<statement::expression_form>().text,
                    point, nullptr);
            return;
        case statement_kind::block:
        case statement_kind::unsafe_block: {
            const auto& form = value.as<statement::block_form>();
            on_list(form.body);
            for (auto index = form.parameters.size(); index-- > 0;) {
                const auto& parameter = form.parameters[index];
                on_text(key(text_key::part::parameter, index), parameter.initializer,
                        scopes.at(parameter), nullptr);
            }
            return;
        }
        case statement_kind::defer_statement:
            on_list(value.as<statement::block_form>().body);
            return;
        case statement_kind::try_statement: {
            const auto& form = value.as<statement::block_form>();
            for (const auto& handler : form.handlers) on_list(handler.body);
            on_list(form.body);
            return;
        }
        case statement_kind::if_statement: {
            const auto& form = value.as<statement::if_form>();
            on_list(form.else_body);
            on_list(form.body);
            on_text(key(condition), form.condition, point, nullptr);
            return;
        }
        case statement_kind::while_statement:
        case statement_kind::do_statement: {
            const auto& form = value.as<statement::loop_form>();
            on_text(key(condition), form.condition, point, nullptr);
            on_text(key(next), form.next, point, nullptr);
            on_list(form.body);
            return;
        }
        case statement_kind::for_statement: {
            const auto& form = value.as<statement::loop_form>();
            on_text(key(next), form.next, point, nullptr);
            on_list(form.body);
            on_text(key(condition), form.condition, point, nullptr);
            return;
        }
        case statement_kind::contract_statement: {
            const auto& form = value.as<statement::contract_form>();
            on_text(key(message), form.message, point, nullptr);
            on_text(key(condition), form.condition, point, nullptr);
            on_text(key(group), form.group_expression(), point, nullptr);
            for (auto index = std::size_t{0}; index < form.flags.size(); ++index) {
                on_text(key(flag, index), form.flags[index], point, nullptr);
            }
            return;
        }
        case statement_kind::break_statement:
        case statement_kind::continue_statement:
        case statement_kind::using_declaration:
            return;
        }
    }

private:
    // A loop whose body is being walked, with whether the local is live after it.
    struct loop_entry final {
        std::string_view label;
        std::size_t label_instance;
        bool live_after;
    };

    Client& client_;
    const scope_model& scopes_;
    // Whether the local is live after a `return` or `throw`: in a `try` body
    // whose handler it is live in, or while probing.
    bool live_at_exit_ = false;
    // Whether it is live after a `continue`: inside a loop's body, or while probing.
    bool live_at_jump_ = false;
    // The loops whose bodies are being walked, innermost last.
    std::vector<loop_entry> loops_;
    // For each statement list, the index of its first exit and of its defer statements.
    std::unordered_map<const statement_list*, std::size_t> exits_;
    std::unordered_map<const statement_list*, std::vector<std::size_t>> defers_;

    // Whether the body of `loop` uses the local, given `live` after the loop.
    // The body is live at its end and at a `continue` of this loop or of one
    // nested in it, and a `break` of this loop is live as the loop's end is.
    auto loop_body(const statement::loop_form& loop, bool live) -> bool {
        const auto saved = live_at_jump_;
        const auto before = client_.uses_found();
        live_at_jump_ = true;
        loops_.push_back({loop.label, loop.label_instance, live});
        static_cast<void>(walk_statements(loop.body, 0, true));
        loops_.pop_back();
        live_at_jump_ = saved;
        return client_.uses_found() != before;
    }

    [[nodiscard]] auto is_exit(const statement& value) const -> bool {
        switch (value.kind) {
        case statement_kind::return_statement:
        case statement_kind::break_statement:
        case statement_kind::continue_statement:
            return true;
        case statement_kind::expression:
        case statement_kind::discard_statement: {
            const auto& text = value.as<statement::expression_form>().text;
            const auto& tokens = text.tree().tokens;
            if (!tokens.empty() && tokens.front().text == "throw") return true;
            return client_.stops(text, scopes_.at(value));
        }
        default:
            return false;
        }
    }

    // The index of the first exit of `statements` (`is_exit`), or their size.
    auto first_exit(const statement_list& statements) -> std::size_t {
        const auto [found, added] = exits_.try_emplace(&statements, statements.size());
        if (added) {
            for (auto index = std::size_t{0}; index < statements.size(); ++index) {
                if (is_exit(*statements[index])) {
                    found->second = index;
                    break;
                }
            }
        }
        return found->second;
    }

    auto defers_in(const statement_list& statements) -> const std::vector<std::size_t>& {
        const auto [found, added] = defers_.try_emplace(&statements);
        if (added) {
            for (auto index = std::size_t{0}; index < statements.size(); ++index) {
                if (statements[index]->kind == statement_kind::defer_statement) {
                    found->second.push_back(index);
                }
            }
        }
        return found->second;
    }
};

}
