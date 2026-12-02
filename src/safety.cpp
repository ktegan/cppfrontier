#include <cppfrontier/expression.hpp>
#include <cppfrontier/pipeline.hpp>

#include "cpp1_text.hpp"

#include <algorithm>
#include <cctype>
#include <array>
#include <functional>
#include <limits>
#include <map>
#include <optional>
#include <memory>
#include <set>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <unordered_map>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

#include "brackets.hpp"
#include "cpp1_expression_renderer.hpp"
#include "cpp1_text.hpp"
#include "ir_walk.hpp"
#include "capture_changes.hpp"
#include "no_return.hpp"
#include "known_types.hpp"
#include "mentions.hpp"
#include "parser_context.hpp"
#include "scope_model.hpp"

namespace cppfrontier {
namespace {

enum class initialization_state : std::uint8_t {
    uninitialized,
    partial,
    initialized,
};

// Experiment `use-after-move`: whether a name has been moved from on the
// current path since it was last assigned.
enum class move_state : std::uint8_t { not_moved, maybe_moved, moved };

struct local_state final {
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
    // The number of loops enclosing the declaration.
    int loop_depth = 0;
    // A local or parameter whose explicit moves are followed (experiment
    // `use-after-move`): not a scalar, whose move is a copy.
    bool tracks_moves = false;
    move_state moved = move_state::not_moved;
    // The statement that moved it.
    source_span moved_at;
    // While a loop is analyzed again from the state of its next iteration:
    // the statement inside the loop whose move reached this iteration.
    std::optional<source_span> carried;
    // The `@linear` type of a value that must be consumed exactly once, or null.
    const scope_model::entry* linear_type = nullptr;
    // An `inout` or `out` parameter, whose value is the caller's: a linear
    // one must not be left moved from.
    bool borrowed = false;
    // A let-else name, a reference into its value, which only `move` moves.
    bool refers = false;
};

using scope_entry = scope_model::entry;

// The states of the locals of a function, ordered by declaration, so that
// diagnostics are reported in a stable order. A copy shares its nodes with
// the original until either changes: a 16-way trie on the index of each
// local's entry, whose branches keep the marks of the locals under them, so
// that finding the locals with a mark skips the branches without one, and
// comparing two maps skips the branches they share.
class local_map final {
public:
    enum mark : std::uint8_t {
        // A deferred local, not a named return value, not yet initialized,
        // which must be initialized in declaration order.
        ordered = 1,
        not_initialized = 2,
        // A deferred local initialized on some path, not yet known to be
        // initialized on a path that left its scope.
        unmarked_leaving = 4,
        returned = 8,
        named_return_moves = 16,
        linear = 32,
        // Carrying a move from the previous iteration of a loop.
        carried_move = 64,
    };

    [[nodiscard]] auto find(const scope_entry* entry) const -> const local_state* {
        const auto* found = item_of(entry);
        return found != nullptr ? &found->state : nullptr;
    }
    [[nodiscard]] auto contains(const scope_entry* entry) const -> bool {
        return item_of(entry) != nullptr;
    }
    [[nodiscard]] auto at(const scope_entry* entry) const -> const local_state& {
        const auto* found = find(entry);
        if (found == nullptr) throw std::out_of_range{"local_map::at"};
        return *found;
    }

    // The state of `entry`, which must be in the map, to change; a
    // reference is valid until the map is copied or searched by mark.
    auto edit(const scope_entry* entry) -> local_state& {
        auto* found = scopes_ != nullptr ? slot(scopes_->index_of(*entry), false) : nullptr;
        if (found == nullptr) throw std::out_of_range{"local_map::edit"};
        return found->state;
    }

    // The state of `entry` in `scopes`, added if it is not in the map, to change.
    auto insert(const scope_model& scopes, const scope_entry& entry) -> local_state& {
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
              [&](const item& value) { return (marks_of(value.state) & marks) != 0; },
              [&](const scope_entry* entry, const local_state&) { result.push_back(entry); });
        return result;
    }

    // The locals marked `ordered` that are declared before `position`, in order.
    [[nodiscard]] auto ordered_before(source_position position) const
        -> std::vector<const scope_entry*> {
        auto result = std::vector<const scope_entry*>{};
        visit(root_.get(), height_,
              [&](const branch& node) {
                  const auto& marks = summary(node);
                  return (marks.marks & ordered) != 0 && earlier(marks.earliest, position);
              },
              [&](const item& value) {
                  return (marks_of(value.state) & ordered) != 0 &&
                      earlier(value.state.declaration.begin, position);
              },
              [&](const scope_entry* entry, const local_state&) { result.push_back(entry); });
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
        local_state state;
    };
    struct marks_summary final {
        std::uint8_t marks = 0;
        // The earliest declaration of a local marked `ordered`.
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

    static auto marks_of(const local_state& local) -> std::uint8_t {
        auto result = std::uint8_t{0};
        const auto initialized = local.initialization == initialization_state::initialized;
        if (local.deferred && !local.named_return && !initialized) result |= ordered;
        if (!initialized) result |= not_initialized;
        if (local.deferred && local.initialization != initialization_state::uninitialized &&
            !local.initialized_before_leaving) {
            result |= unmarked_leaving;
        }
        if (local.returned) result |= returned;
        if (local.named_return && local.tracks_moves) result |= named_return_moves;
        if (local.linear_type != nullptr) result |= linear;
        if (local.carried) result |= carried_move;
        return result;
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
                const auto marks = marks_of(value);
                result.marks |= marks;
                if ((marks & ordered) != 0 && earlier(value.declaration.begin, result.earliest)) {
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

    // Whether the call that `value` is a whole argument of passes it by
    // `copy`, `move` or `forward`: every candidate of the call, and at least
    // one, has such a parameter there, a parameter pack for `xs...`, and no
    // Cpp1 line may declare another overload. The callee `f` of `f()` passes
    // the implicit `this` of a member function.
    [[nodiscard]] static auto passes_by_value(const mention& value,
                                              const call_candidates& candidates) -> bool {
        const auto by_value = [&](const parameter& found) {
            return (found.is_variadic || !value.spread) &&
                (found.passing == passing_style::copy ||
                 found.passing == passing_style::move ||
                 found.passing == passing_style::forward);
        };
        return !candidates.cpp1_named &&
            candidates.all_bind(value.callee_of != nullptr ? 0 : value.argument, by_value);
    }

    [[nodiscard]] auto passes_by_value(const mention& value, scope_point point) const -> bool {
        return passes_by_value(value, candidates(value, point));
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

    // Whether a candidate of the call whose receiver is `value` takes it as
    // `inout this`, which an rvalue receiver would not call: unless every
    // candidate does, which is `inout-last-use`, the receiver is not moved.
    [[nodiscard]] static auto may_take_inout_this(const mention& value,
                                                  const call_candidates& candidates) -> bool {
        return (value.callee_of != nullptr || value.argument == 0) &&
            candidates.any_binds(0, [](const parameter& found) {
                return found.name == "this" && found.passing == passing_style::inout;
            });
    }

private:
    const known_types& types_;
};

struct analysis_state final {
    local_map locals;
    // Set after a `return`, `throw`, `break` or `continue`; such a branch does
    // not reach the code after its if.
    bool leaves = false;
};

// The loop being analyzed: the states at each `break` and `continue` that
// targets it, which reach the code after the loop and its next iteration.
struct loop_frame final {
    std::string label;
    // The loop depth of the body: locals declared at this depth or deeper
    // leave their scope at a jump to this loop.
    int depth = 1;
    // The number of defer statements registered outside the loop.
    std::size_t defers = 0;
    std::vector<analysis_state> breaks;
    std::vector<analysis_state> continues;
};

// How a text uses one local.
struct local_use final {
    mention_role role = mention_role::read;
    // The token of the mention in the text, or of the string or function
    // expression holding it.
    std::size_t token = 0;
    // For a linear local, a whole name that passes the value on: a whole
    // initializer, or a whole argument for a `copy`, `move` or `forward`
    // parameter.
    bool passes = false;
    // It passes the value on without moving it, in a defer body or a loop
    // that does not declare it.
    bool unmoved = false;
    // The inspect alternatives holding the mention, outermost first, as the
    // inspect expression and the index of the alternative among its children.
    std::vector<std::pair<const expression*, std::size_t>> alternatives;
    // The operands holding the mention that are evaluated on some paths only,
    // outermost first, as the node and the index of the operand among its
    // children: an inspect alternative, and an operand after the first of
    // `&&` or `||`.
    std::vector<std::pair<const expression*, std::size_t>> choices;
    // It is in the guard or value of a for-comprehension, which is evaluated
    // once per element.
    bool repeated = false;
    // Where a mention in a capture `x$` is, which `token` does not say.
    std::optional<source_span> span;
    // The token indices from the outermost text, as `mention::path`.
    std::vector<std::size_t> path;
    // The text whose interpolation holds the mention, which `where` locates
    // in it only when it is reported.
    const parsed_expression* interpolated = nullptr;

    [[nodiscard]] auto where() const -> std::optional<source_span>;
};

// The group of a contract as an expression, as in `assert<group*>(c)`; empty
// for the default group and `unevaluated`.
auto contract_group_text(const contract_clause& clause) -> parsed_expression {
    if (clause.group.empty() || clause.group == "_" || clause.group == "default" ||
        clause.group == "unevaluated") {
        return {};
    }
    return parsed_expression{clause.group, false, false, false, clause.group_begin};
}

// The uses of the locals of `state` in a text, by local.
using local_uses = std::map<const scope_entry*, std::vector<local_use>>;

// For the moves of a local on one path through a text: `move name` moves
// it, and passing a linear value on consumes it, except in a contract;
// `name = value` and `out name` assign it, and any other use reads it.
struct move_access final {
    int moves = 0;
    int reads = 0;
    bool assigned = false;

    auto operator<=>(const move_access&) const = default;
};

auto add_use(move_access& result, const local_use& use, bool linear, bool contract) -> void {
    if (use.role == mention_role::assigned || use.role == mention_role::out) {
        result.assigned = true;
    }
    else if (linear ? !contract && (use.role == mention_role::moved || use.passes)
                    : use.role == mention_role::moved) {
        ++result.moves;
    }
    else {
        ++result.reads;
    }
}

// The distinct accesses of the paths through a text that `uses` make, from
// the alternatives at `depth`: the uses in one alternative of an inspect
// expression exclude those in its other alternatives.
auto move_accesses(const std::vector<const local_use*>& uses, bool linear, bool contract,
                   std::size_t depth = 0) -> std::vector<move_access> {
    auto common = move_access{};
    auto inspects = std::map<const expression*, std::map<std::size_t,
                                                         std::vector<const local_use*>>>{};
    for (const auto* use : uses) {
        if (use->alternatives.size() == depth) {
            add_use(common, *use, linear, contract);
        }
        else {
            const auto& [inspect, index] = use->alternatives[depth];
            inspects[inspect][index].push_back(use);
        }
    }
    auto result = std::vector<move_access>{common};
    for (const auto& [inspect, alternatives] : inspects) {
        auto choices = std::set<move_access>{};
        const auto count = std::count_if(inspect->children.begin(), inspect->children.end(),
            [](const expression& child) { return child.kind == expression_kind::alternative; });
        if (static_cast<std::size_t>(count) > alternatives.size()) {
            choices.insert(move_access{});
        }
        for (const auto& [index, group] : alternatives) {
            for (const auto& nested : move_accesses(group, linear, contract, depth + 1)) {
                choices.insert(nested);
            }
        }
        auto combined = std::set<move_access>{};
        for (const auto& path : result) {
            for (const auto& choice : choices) {
                combined.insert({path.moves + choice.moves, path.reads + choice.reads,
                                 path.assigned || choice.assigned});
            }
        }
        result.assign(combined.begin(), combined.end());
    }
    return result;
}

// Whether `node` is a chain of `&&` or of `||`, whose later operands are
// evaluated on some paths only.
auto is_short_circuit(const expression_text& text, const expression& node) -> bool {
    if (node.kind != expression_kind::binary || node.children.size() < 2) return false;
    const auto op = node.children.front().last;
    return op < text.tokens.size() &&
        (text.tokens[op].text == "&&" || text.tokens[op].text == "||");
}

// The index of the child of `node` that holds token `token`, if any.
auto child_holding(const expression& node, std::size_t token) -> std::optional<std::size_t> {
    // The children are ordered and do not overlap.
    const auto next = std::upper_bound(node.children.begin(), node.children.end(), token,
        [](std::size_t value, const expression& child) { return value < child.first; });
    if (next == node.children.begin() || token >= std::prev(next)->last) return std::nullopt;
    return static_cast<std::size_t>(std::prev(next) - node.children.begin());
}

// Sets `use.alternatives` and `use.choices` for the mention at token `token` of `text`.
auto locate_use(const expression_text& text, std::size_t token, local_use& use) -> void {
    for (const auto* parent = &text.root;;) {
        const auto index = child_holding(*parent, token);
        if (!index) break;
        const auto& child = parent->children[*index];
        if (parent->kind == expression_kind::inspect &&
            child.kind == expression_kind::alternative) {
            use.alternatives.emplace_back(parent, *index);
            use.choices.emplace_back(parent, *index);
        }
        else if (*index > 0 && is_short_circuit(text, *parent)) {
            use.choices.emplace_back(parent, *index);
        }
        if (parent->kind == expression_kind::comprehension && *index > 0) use.repeated = true;
        parent = &child;
    }
}

// Whether C++17 sequences the evaluation of child `first` of `node` before its
// child `second`: the operands of `<<`, `>>`, `&&` and `||` and the elements of
// a list `(a, b)`, a braced list in Cpp1, left to right, an assignment's
// right operand before its left, and an `inspect` subject before its
// alternatives. Other operands, such as those of `+` and the
// arguments of a call, are unsequenced.
auto sequenced(const expression_text& text, const expression& node, std::size_t first,
               std::size_t second) -> bool {
    switch (node.kind) {
    case expression_kind::binary: {
        const auto op = binary_operator(text.tokens, node, 1);
        return first < second && (op == "<<" || op == ">>" || op == "&&" || op == "||");
    }
    case expression_kind::assignment:
        return first == 1 && second == 0;
    case expression_kind::group:
        return node.children.size() > 1 && first < second;
    case expression_kind::inspect:
        return first == 0 && second > 1;
    default:
        return false;
    }
}

// Whether the mention at token `first` of `text` is evaluated before the one at
// `second`, by the `sequenced` order of the operands where they part. With
// `whenever`, also whenever the second is: the first is not in an operand,
// below that point, that is evaluated on some paths only.
auto evaluated_before(const expression_text& text, std::size_t first, std::size_t second,
                      bool whenever) -> bool {
    const auto* node = &text.root;
    for (;;) {
        const auto one = child_holding(*node, first);
        const auto other = child_holding(*node, second);
        if (!one || !other) return false;
        if (*one == *other) {
            node = &node->children[*one];
            continue;
        }
        if (!sequenced(text, *node, *one, *other)) return false;
        if (!whenever) return true;
        // The first's operands below the split are evaluated whenever their parents are.
        for (node = &node->children[*one];;) {
            const auto index = child_holding(*node, first);
            if (!index) return true;
            const auto& child = node->children[*index];
            if ((node->kind == expression_kind::inspect &&
                 child.kind == expression_kind::alternative) ||
                (*index > 0 && is_short_circuit(text, *node))) {
                return false;
            }
            node = &child;
        }
    }
}

// Whether the mention at token `token` of `text`, a condition, is evaluated
// whenever the condition is `outcome`: every operand of a chain of `&&` is
// evaluated when it is true, and of `||` when it is false, through `!` and
// parentheses.
auto evaluated_on_outcome(const expression_text& text, std::size_t token, bool outcome)
    -> bool {
    auto known = std::optional<bool>{outcome};
    for (const auto* node = &text.root;;) {
        const auto index = child_holding(*node, token);
        if (!index) return true;
        const auto& child = node->children[*index];
        if (is_short_circuit(text, *node)) {
            const auto conjunction = text.tokens[node->children.front().last].text == "&&";
            if (!known || *known != conjunction) {
                if (*index > 0) return false;
                known.reset();
            }
        }
        else if (node->kind == expression_kind::inspect &&
                 child.kind == expression_kind::alternative) {
            return false;
        }
        else if (known && node->kind == expression_kind::prefix) {
            for (auto op = node->first; op < child.first; ++op) {
                if (text.tokens[op].text == "!") known = !*known;
                else known.reset();
                if (!known) break;
            }
        }
        else if ((node->kind != expression_kind::group &&
                  node->kind != expression_kind::sequence) || node->children.size() != 1) {
            known.reset();
        }
        node = &child;
    }
}

// Whether one of `outs`, `out` arguments, is evaluated on every path through
// the operands from the choices at `depth`.
auto evaluated_on_every_path(const std::vector<const local_use*>& outs, std::size_t depth = 0)
    -> bool {
    auto groups = std::map<const expression*, std::map<std::size_t,
                                                       std::vector<const local_use*>>>{};
    for (const auto* use : outs) {
        if (use->choices.size() == depth) return true;
        const auto& [node, index] = use->choices[depth];
        groups[node][index].push_back(use);
    }
    for (const auto& [node, operands] : groups) {
        // Every alternative of an inspect.
        if (node->kind != expression_kind::inspect) continue;
        const auto needed = static_cast<std::size_t>(std::count_if(node->children.begin(),
            node->children.end(),
            [](const expression& child) { return child.kind == expression_kind::alternative; }));
        const auto covered = std::count_if(operands.begin(), operands.end(),
            [&](const auto& operand) { return evaluated_on_every_path(operand.second, depth + 1); });
        if (static_cast<std::size_t>(covered) == needed) return true;
    }
    return false;
}

// The second of two `out` arguments in `uses` that can both be evaluated,
// that is not in different alternatives of one inspect expression.
auto repeated_out(const std::vector<local_use>& uses) -> const local_use* {
    const auto exclusive = [](const local_use& a, const local_use& b) {
        const auto depth = std::min(a.alternatives.size(), b.alternatives.size());
        for (auto index = std::size_t{0}; index < depth; ++index) {
            if (a.alternatives[index].first != b.alternatives[index].first) return false;
            if (a.alternatives[index].second != b.alternatives[index].second) return true;
        }
        return false;
    };
    for (auto later = std::size_t{0}; later < uses.size(); ++later) {
        if (uses[later].role != mention_role::out) continue;
        for (auto earlier = std::size_t{0}; earlier < later; ++earlier) {
            if (uses[earlier].role == mention_role::out && !exclusive(uses[earlier], uses[later])) {
                return &uses[later];
            }
        }
    }
    return nullptr;
}

// For the initialization of a deferred local: `name = value` assigns it when
// it is the first use other than an `out` argument, `out name` assigns it
// when an `out` argument is evaluated on every path, and any other use reads
// it, unless an `out` argument is evaluated before it whenever it is.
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
        else if (std::none_of(outs.begin(), outs.end(), [&](const local_use* out) {
                     return evaluated_before(text, out->token, use.token, true);
                 })) {
            result.read_at(use.token, &use);
        }
    }
    result.out_argument = evaluated_on_every_path(outs);
    result.conditional_out = !outs.empty() && !result.out_argument;
    return result;
}

// The span of token `token` of `text`, or `fallback` when the text does not
// know where it begins.
auto token_span(const parsed_expression& text, std::size_t token, source_span fallback)
    -> source_span {
    const auto begin = text.position_of(token);
    if (!begin) return fallback;
    auto end = *begin;
    end.column += static_cast<std::uint32_t>(text.tree().tokens[token].text.size());
    return {*begin, end};
}

// The span of the name that the mention `path` of `text` names in an
// interpolation of a string literal, or nullopt for one outside a literal.
auto interpolated_span(const parsed_expression& text, const std::vector<std::size_t>& path)
    -> std::optional<source_span> {
    const auto& tokens = text.tree().tokens;
    if (path.size() < 3 || path.front() >= tokens.size() ||
        tokens[path.front()].kind != expression_token_kind::string) {
        return std::nullopt;
    }
    const auto begin = text.position_of(path.front());
    const auto& literal = tokens[path.front()].text;
    auto found = interpolated_path_offset(literal, std::span{path}.subspan(1));
    // A literal that names function expressions or captures is written otherwise.
    const auto* rewritten = text.rewritten(path.front());
    const auto& written = rewritten != nullptr ? rewritten->written : literal;
    if (found && written != literal) {
        const auto at = detail::written_offset(written, literal, found->first);
        if (at) found->first = *at;
        else found.reset();
    }
    if (!begin || !found) return std::nullopt;
    auto result = source_span{*begin, *begin};
    for (const auto value : std::string_view{written}.substr(0, found->first)) {
        result.begin.column = value == '\n' ? 1 : result.begin.column + 1;
        if (value == '\n') ++result.begin.line;
    }
    result.end = result.begin;
    result.end.column += static_cast<std::uint32_t>(found->second);
    return result;
}

// The span of `value`, a mention in `text`: a capture's in the capture, and
// one in an interpolation in it.
auto mention_span(const parsed_expression& text, const mention& value, source_span fallback)
    -> source_span {
    if (value.capture != nullptr) return token_span(*value.capture, value.token, fallback);
    return interpolated_span(text, value.path)
        .value_or(token_span(text, value.path.front(), fallback));
}

auto local_use::where() const -> std::optional<source_span> {
    return interpolated != nullptr ? interpolated_span(*interpolated, path) : span;
}

// Joins the move state of another path into `result`.
auto merge_moves(local_state& result, const local_state& other) -> void {
    if (result.moved == move_state::not_moved) result.moved_at = other.moved_at;
    if (result.moved != other.moved) result.moved = move_state::maybe_moved;
}

auto before(const source_position& left, const source_position& right) -> bool {
    return left.line != right.line ? left.line < right.line : left.column < right.column;
}


auto report_once(local_state& state, std::vector<diagnostic>& diagnostics,
                 std::string_view code, source_span span, std::string message) -> void {
    if (state.reported) return;
    diagnostics.push_back({std::string{code}, diagnostic_severity::error, span,
                           std::move(message)});
    state.reported = true;
}

// The note on a diagnostic about `local` not being initialized, for an `out`
// argument that may not have initialized it.
auto out_hint(const local_state& local) -> std::string {
    return local.conditional_out
        ? " (an 'out' argument after '&&' or '||' or in one inspect alternative may not be "
          "evaluated, and does not initialize it)"
        : "";
}

// How a diagnostic names a local, an `out` parameter or a named return value.
auto described(const local_state& local) -> std::string {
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

// The state where `paths`, which split after `before`, meet again. A path
// that leaves does not reach it; when every path leaves, neither does the
// result, which then merges every path, as the state at the end of the body.
auto join(const analysis_state& before, const std::vector<const analysis_state*>& paths)
    -> analysis_state {
    auto result = before;
    result.leaves = true;
    const auto all_leave = std::all_of(paths.begin(), paths.end(),
                                       [](const analysis_state* path) { return path->leaves; });
    // Each path is merged in order: a local reported or initialized before
    // leaving on any path is so after them; the first path that reaches the
    // join, unless every path leaves, gives each local's state, which each
    // later one that reaches it merges into. Merging a state again changes
    // nothing, so of a run of paths with the same state of a local, only
    // whether one leaves, whether one reaches the join and whether the first
    // does count. The runs of each local begin at the first path and at each
    // path whose state of it may differ from the path before; a local of
    // `before` with no other run, which every path leaves as it was, is only
    // initialized before leaving if a path leaves.
    const auto count = paths.size();
    auto leaving = std::vector<std::size_t>(count + 1);
    auto reaching = std::vector<std::size_t>(count + 1);
    auto first = count;
    for (auto index = std::size_t{0}; index < count; ++index) {
        const auto reaches = !paths[index]->leaves || all_leave;
        leaving[index + 1] = leaving[index] + (paths[index]->leaves ? 1 : 0);
        reaching[index + 1] = reaching[index] + (reaches ? 1 : 0);
        if (reaches && first == count) first = index;
    }
    if (first != count) result.leaves = all_leave;
    auto runs = std::unordered_map<const scope_entry*, std::vector<std::size_t>>{};
    for (auto index = std::size_t{0}; index < count; ++index) {
        const auto& previous = index == 0 ? before.locals : paths[index - 1]->locals;
        for (const auto* entry : local_map::differences(previous, paths[index]->locals)) {
            if (!before.locals.contains(entry)) continue;
            auto& begins = runs[entry];
            if (begins.empty()) begins.push_back(0);
            if (index > 0) begins.push_back(index);
        }
    }
    auto changed = std::vector<const scope_entry*>{};
    for (const auto& run : runs) changed.push_back(run.first);
    std::ranges::sort(changed, std::less<>{});
    for (const auto* symbol : changed) {
        const auto& begins = runs.at(symbol);
        for (auto run = std::size_t{0}; run < begins.size(); ++run) {
            const auto begin = begins[run];
            const auto end = run + 1 < begins.size() ? begins[run + 1] : count;
            const auto* found = paths[begin]->locals.find(symbol);
            if (found == nullptr) continue;
            auto& local = result.locals.edit(symbol);
            // A local reported on any path is not reported again.
            local.reported = local.reported || found->reported;
            local.initialized_before_leaving = local.initialized_before_leaving ||
                found->initialized_before_leaving ||
                (leaving[end] > leaving[begin] &&
                 found->initialization != initialization_state::uninitialized);
            if (reaching[end] == reaching[begin]) continue;
            if (first >= begin) {
                local.initialization = found->initialization;
                local.conditional_out = found->conditional_out;
                local.moved = found->moved;
                local.moved_at = found->moved_at;
                local.carried = found->carried;
            }
            else {
                local.initialization = merge_initialization(local.initialization,
                                                            found->initialization);
                local.conditional_out = local.conditional_out || found->conditional_out;
                merge_moves(local, *found);
                if (!local.carried) local.carried = found->carried;
            }
        }
    }
    // Only a deferred local's initialization before leaving is reported.
    if (leaving[count] > 0) {
        for (const auto* entry : before.locals.marked(local_map::unmarked_leaving)) {
            if (!runs.contains(entry)) result.locals.edit(entry).initialized_before_leaving = true;
        }
    }
    return result;
}

// An `if` that initializes a local on one branch but not the other. A
// partial branch was already reported by the nested `if` that produced it.
auto check_branch_initialization(analysis_state& before, const analysis_state& first,
                                 const analysis_state& second, source_span span,
                                 std::vector<diagnostic>& diagnostics) -> void {
    // A local that neither branch changes is merged as it was.
    auto changed = local_map::differences(before.locals, first.locals);
    const auto second_changed = local_map::differences(before.locals, second.locals);
    changed.insert(changed.end(), second_changed.begin(), second_changed.end());
    std::ranges::sort(changed, std::less<>{});
    changed.erase(std::unique(changed.begin(), changed.end()), changed.end());
    for (const auto* symbol : changed) {
        const auto* first_state = first.locals.find(symbol);
        const auto* second_state = second.locals.find(symbol);
        if (!before.locals.contains(symbol) || first_state == nullptr || second_state == nullptr) {
            continue;
        }
        const auto merged = merge_initialization(
            first_state->initialization, second_state->initialization);
        const auto& local = before.locals.at(symbol);
        if (merged == initialization_state::partial &&
            local.initialization != initialization_state::partial &&
            first_state->initialization != initialization_state::partial &&
            second_state->initialization != initialization_state::partial) {
            diagnostics.push_back({
                "initialization-branch-mismatch", diagnostic_severity::error, local.declaration,
                described(local) +
                    " must be initialized on both branches or neither branch"});
            diagnostics.push_back({
                "initialization-branch-mismatch", diagnostic_severity::error, span,
                "\"if\" initializes " + local.name + " on one branch but not the other"});
            before.locals.edit(symbol).reported = true;
        }
    }
}

// A diagnostic of the flow analysis about a local, keyed by a code and a
// position, which is reported once.
using flow_report = std::tuple<const scope_entry*, std::string_view, std::uint32_t, std::uint32_t>;

struct analysis_context final {
    std::vector<diagnostic>& diagnostics;
    initialization_plan& plan;
    const scope_model& scopes;
    const std::vector<function_expression>& expressions;
    const known_callees& callees;
    // Experiment `use-after-move`.
    bool use_after_move = false;
    // Experiment `try-operator`, whose `?` may return early.
    bool try_operator = false;
    // The loops enclosing the statement being analyzed, innermost last.
    std::vector<loop_frame>* loops;
    // The defer statements registered in the enclosing blocks, with their
    // loop depths, in order of registration.
    std::vector<std::pair<const statement*, int>>* defers;
    // The `@linear` types declared in the program.
    const std::set<symbol_id>* linear_types;
    std::set<flow_report>* reported;
    // The assignments, by statement and target token, analyzed where their
    // deferred local was initialized.
    std::set<std::pair<statement_id, std::size_t>>* assignments;
    // While a loop is analyzed again from the state of its next iteration,
    // where `move-in-loop` is reported; other diagnostics go to `diagnostics`
    // and are dropped, since the first pass found them.
    std::vector<diagnostic>* loop_diagnostics = nullptr;
    // The `that` of the copy constructor being analyzed, which a capture
    // `that$` would copy by calling the constructor again; and its span.
    const scope_entry* copied_that = nullptr;
    source_span copy_span;
    // Inside a `try` block with handlers: the states in which it may throw,
    // and the number of defer statements registered outside it.
    std::vector<analysis_state>* throws = nullptr;
    std::size_t throw_defers = 0;
    // In a defer body, the names declared outside it, which have no definite
    // last use there, so passing one on does not move it.
    const local_map* unmoved = nullptr;
    // The locals the postconditions read where they are checked, after every
    // return, each with its first mention there.
    const std::vector<std::pair<const scope_entry*, source_span>>* postcondition_reads = nullptr;
    // The function returns a value, so no path may fall off the end of its body.
    bool returns_value = false;
    // A constructor's leading member statements `m = x;`, which initialize `m`.
    const std::set<statement_id>* member_initializations = nullptr;

    // Whether moves are followed: for every tracked name under experiment
    // `use-after-move`, and for values of `@linear` types under `linear`.
    [[nodiscard]] auto follows_moves() const -> bool {
        return use_after_move || !linear_types->empty();
    }

    // Whether `entry` has no report `code` at `at` yet, which records it.
    // While a loop is analyzed again, only `move-in-loop`, a report of `carried`, is made.
    [[nodiscard]] auto first_report(const scope_entry& entry, std::string_view code,
                                    source_span at, bool carried = false) const -> bool {
        return (loop_diagnostics == nullptr || carried) &&
            reported->insert({&entry, code, at.begin.line, at.begin.column}).second;
    }
};

auto same_position(const source_span& left, const source_span& right) -> bool {
    return left.begin.line == right.begin.line && left.begin.column == right.begin.column;
}

// The `@linear` type of the known type of `entry`, or null.
auto linear_type_of(const scope_entry& entry, const analysis_context& context)
    -> const scope_entry* {
    if (context.linear_types->empty()) return nullptr;
    const auto& types = context.callees.types();
    const auto type = types.type_of(entry);
    const auto* found = type ? types.declared_type(*type) : nullptr;
    return found != nullptr && context.linear_types->contains(found->symbol) ? found : nullptr;
}

// What the let-else name `entry` refers into, by the name its value leads
// with: an object the function owns (a temporary, a local, or a `copy`,
// `move` or `forward` parameter), a const one (an `in` parameter, `this`
// included), or another the function does not own, such as a dereferenced
// pointer's. A local that refers into another object, a let-else name, a
// condition binding or a reference, refers into what that object is.
enum class let_else_referent : std::uint8_t { owned, constant, borrowed };

auto bound_name(const scope_model::entry& entry, const scope_model& scopes) -> std::string_view;

auto let_else_referent_of(const scope_entry& entry, const scope_model& scopes)
    -> let_else_referent {
    const auto& declaring = *entry.declaring_statement;
    const auto& tree = let_else_initializer(declaring)->tree();
    const auto* value = &tree.root.children.front().children[0];
    while (value->kind == expression_kind::member || value->kind == expression_kind::subscript ||
           (value->kind == expression_kind::postfix && tree.tokens[value->op].text != "*") ||
           (value->kind == expression_kind::group && value->children.size() == 1)) {
        value = &value->children.front();
    }
    if (value->kind == expression_kind::postfix) return let_else_referent::borrowed;
    if (value->kind != expression_kind::name) return let_else_referent::owned;
    auto name = tree.tokens[value->first].text;
    const auto* found = scopes.lookup(name, scopes.at(declaring));
    for (const auto* from = &entry; found != nullptr && found != from &&
             found->kind == scope_model::entry_kind::object &&
             found->declared_parameter == nullptr && found->declaring_statement != nullptr &&
             !found->is_static_or_alias && !(name = bound_name(*found, scopes)).empty();) {
        from = found;
        found = scopes.lookup(name, scopes.at(*found->declaring_statement));
    }
    if (found == nullptr) {
        return name == "this" ? let_else_referent::borrowed : let_else_referent::owned;
    }
    if (const auto* parameter = found->declared_parameter) {
        if (is_this_parameter(*parameter) || parameter->passing == passing_style::in) {
            return let_else_referent::constant;
        }
        return parameter->passing == passing_style::inout ||
                parameter->passing == passing_style::out
            ? let_else_referent::borrowed : let_else_referent::owned;
    }
    return found->kind == scope_model::entry_kind::object &&
            found->declaring_statement != nullptr && !found->is_static_or_alias
        ? let_else_referent::owned : let_else_referent::borrowed;
}

// Declares the local or parameter `entry` at loop depth `loop_depth`. The
// moves are followed of one that owns its value or is an `inout` or `out`
// parameter, when its type is known: under `use-after-move` unless it is a
// scalar, whose move is a copy, and when it is linear.
auto declare(analysis_state& state, const scope_entry& entry, int loop_depth,
             const analysis_context& context) -> local_state& {
    const auto* parameter = entry.declared_parameter;
    const auto* form = entry.declaring_statement != nullptr
        ? std::get_if<statement::declaration_form>(&entry.declaring_statement->form) : nullptr;
    const auto* declaration = form != nullptr && form->declaration ? &*form->declaration : nullptr;
    // A statement parameter has an initializer.
    const auto initialized = parameter != nullptr
        ? parameter->passing != passing_style::out ||
            entry.kind == scope_model::entry_kind::statement_parameter
        : declaration == nullptr || !declaration->initializer.empty();
    auto& local = state.locals.insert(context.scopes, entry);
    local.declaration = entry.span;
    local.name = entry.name;
    local.initialization = initialized ? initialization_state::initialized
                                       : initialization_state::uninitialized;
    local.deferred = !initialized;
    local.loop_depth = loop_depth;
    const auto* destructuring = entry.declaring_statement != nullptr
        ? std::get_if<statement::destructuring_form>(&entry.declaring_statement->form) : nullptr;
    local.refers = (form != nullptr && form->is_let_else) ||
        (destructuring != nullptr && destructuring->is_let_else);
    local.named_return = declaration != nullptr && declaration->is_named_return;
    local.returned = local.named_return || (parameter != nullptr && !initialized);
    // An `in` parameter is a const reference, which a move copies; so is a
    // let-else name into a const value. Only a let-else name into an owned
    // value must be consumed.
    const auto passing = parameter != nullptr ? parameter->passing : passing_style::move;
    const auto referent = local.refers ? let_else_referent_of(entry, context.scopes)
                                       : let_else_referent::owned;
    if (entry.is_static_or_alias || passing == passing_style::in ||
        referent == let_else_referent::constant) {
        return local;
    }
    if (!local.named_return && referent == let_else_referent::owned) {
        local.linear_type = linear_type_of(entry, context);
    }
    local.borrowed = passing == passing_style::inout || passing == passing_style::out;
    const auto type = context.callees.types().type_of(entry);
    local.tracks_moves = local.linear_type != nullptr ||
        (context.use_after_move && type && !known_types::is_scalar(*type));
    return local;
}

auto declare_bindings(analysis_state& state, const std::vector<statement::binding>& bindings,
                      int loop_depth, const analysis_context& context) -> void {
    for (const auto& binding : bindings) {
        if (const auto* entry = context.scopes.declared_by(binding)) {
            declare(state, *entry, loop_depth, context);
        }
    }
}

// Reports a `@linear` value that a path leaving its scope has not consumed,
// or for an `inout` or `out` parameter, has left moved from.
auto report_unconsumed(const scope_entry& entry, const local_state& local,
                       const analysis_context& context) -> void {
    if (local.linear_type == nullptr ||
        local.moved == (local.borrowed ? move_state::not_moved : move_state::moved) ||
        !context.first_report(entry, "linear-not-consumed", local.declaration)) {
        return;
    }
    context.diagnostics.push_back({"linear-not-consumed", diagnostic_severity::error,
        local.declaration, local.linear_type->name + " " + local.name +
        (local.borrowed ? " is moved from and not reassigned on every path"
                        : " is not consumed on every path")});
}

// Reports the `@linear` values declared at `loop_depth` or deeper, whose
// scope the current path leaves.
auto report_unconsumed(const analysis_state& state, const analysis_context& context,
                       int loop_depth) -> void {
    for (const auto* entry : state.locals.marked(local_map::linear)) {
        const auto& local = state.locals.at(entry);
        if (local.loop_depth >= loop_depth) report_unconsumed(*entry, local, context);
    }
}

// Whether `local` is the declaration its name finds at `point`.
auto names(const scope_model& scopes, const scope_entry* local, const local_state& state,
           scope_point point) -> bool {
    return scopes.lookup(state.name, point) == local;
}

// Whether a capture copies the object `name` names whole, `that$` or `(that)$`.
auto captures_whole(const parsed_expression& capture, std::string_view name) -> bool {
    const auto& tree = capture.tree();
    const auto* whole = whole_expression(tree);
    return whole != nullptr && is_single_name(*whole) && tree.tokens[whole->first].text == name;
}

// In a copy constructor, a capture of `that` or `this` whole copies it with
// the constructor being defined.
auto report_copy_capture(const parsed_expression& capture, source_span at,
                         const analysis_context& context) -> void {
    for (const auto name : {std::string_view{"that"}, std::string_view{"this"}}) {
        if (context.copied_that == nullptr || !captures_whole(capture, name) ||
            !context.first_report(*context.copied_that, "copy-captures-that", at)) {
            continue;
        }
        context.diagnostics.push_back({"copy-captures-that", diagnostic_severity::error, at,
            "capturing '" + std::string{name} + "' copies it with this copy constructor, which "
            "recurses; capture its members instead, as '" + std::string{name} + ".member$'"});
    }
}

// The initializer of the local `entry` when it is a for-comprehension over a
// source that is visibly a range, a view of what the comprehension mentions.
auto viewing_comprehension(const scope_entry& entry, const analysis_context& context)
    -> const parsed_expression* {
    const auto* declaring = entry.declaring_statement;
    const auto* form = declaring != nullptr
        ? std::get_if<statement::declaration_form>(&declaring->form) : nullptr;
    if (form == nullptr || !form->declaration || form->declaration->initializer.empty()) {
        return nullptr;
    }
    const auto& initializer = form->declaration->initializer;
    const auto* range = whole_expression(initializer.tree());
    if (range == nullptr || range->kind != expression_kind::comprehension) return nullptr;
    while (range->kind == expression_kind::comprehension ||
           (range->kind == expression_kind::group && range->children.size() == 1)) {
        range = &range->children.front();
    }
    return context.callees.types().is_range(initializer.tree(), *range,
                                            context.scopes.at(*declaring))
        ? &initializer : nullptr;
}

// The uses in `text` of the locals of `state` its mentions name at `point`,
// in declaration order. With `initializer`, the text initializes a value, as
// a capture `x$` initializes the capture, and so does the right operand of a
// constructor's leading member statement `m = x;` with `member_initialization`,
// or of the first assignment `d = x;` of a deferred local. At `loop_depth`, a
// local declared outside the loop has no definite last use, and a let-else
// name's last use leaves it a reference.
auto uses_of_locals(const parsed_expression& text, const analysis_state& state,
                    const analysis_context& context, scope_point point, bool initializer,
                    int loop_depth = 0, bool member_initialization = false) -> local_uses {
    auto result = local_uses{};
    const auto* initialized = [&]() -> const expression* {
        const auto* whole = whole_expression(text.tree());
        if (initializer || whole == nullptr || whole->kind != expression_kind::assignment ||
            text.tree().tokens[whole->op].text != "=" || whole->children.size() != 2) {
            return nullptr;
        }
        if (member_initialization) return &whole->children.back();
        const auto& target = whole->children.front();
        if (!is_single_name(target)) return nullptr;
        const auto* entry = context.scopes.lookup(text.tree().tokens[target.first].text, point);
        return entry != nullptr && state.locals.contains(entry) &&
                state.locals.at(entry).initialization == initialization_state::uninitialized
            ? &whole->children.back() : nullptr;
    }();
    for_each_mention(text.tree(), [&](const mention& value) {
        if (value.compile_time || value.function_name) return;
        const auto* entry = context.scopes.lookup(value.name(), point);
        auto captured = std::optional<source_span>{};
        if (value.capture != nullptr) {
            if (const auto begin = value.capture->position_of(value.token)) {
                auto end = *begin;
                end.column += static_cast<std::uint32_t>(value.name().size());
                captured = source_span{*begin, end};
            }
            report_copy_capture(*value.capture, captured.value_or(context.copy_span), context);
        }
        if (entry == nullptr || !state.locals.contains(entry)) return;
        auto passes = false;
        if (state.locals.at(entry).linear_type != nullptr) {
            const auto* whole = whole_expression(*value.text);
            passes = whole != nullptr && whole->first == value.token && is_single_name(*whole) &&
                (value.capture || (initializer && value.text == &text.tree()));
            passes = passes || (initialized != nullptr && value.text == &text.tree() &&
                                is_single_name(*initialized) && initialized->first == value.token);
            if (!passes) passes = context.callees.passes_by_value(value, point);
        }
        auto& use = result[entry].emplace_back(local_use{value.role, value.path.front(), passes});
        use.path = value.path;
        use.unmoved = passes && value.role != mention_role::moved &&
            ((context.unmoved != nullptr && context.unmoved->contains(entry)) ||
             loop_depth > state.locals.at(entry).loop_depth || state.locals.at(entry).refers);
        locate_use(text.tree(), value.path.front(), use);
        if (value.capture == nullptr && value.path.size() >= 3) use.interpolated = &text;
        use.span = captured;
        // A local that a for-comprehension over a range initializes is a view
        // that reads the locals the comprehension mentions where it is used.
        if (const auto* view = viewing_comprehension(*entry, context)) {
            const auto at = context.scopes.at(*entry->declaring_statement);
            for_each_mention(view->tree(), [&](const mention& inner) {
                const auto* target = context.scopes.lookup(inner.name(), at);
                if (inner.compile_time || target == nullptr || target == entry ||
                    !state.locals.contains(target)) {
                    return;
                }
                auto read = use;
                read.role = mention_role::read;
                read.passes = read.unmoved = false;
                result[target].push_back(std::move(read));
            });
        }
        // A name that refers into a local, a let-else name, a condition
        // binding or a reference, reads that local where it is used.
        for (const auto* from = entry; from->declaring_statement != nullptr;) {
            const auto name = bound_name(*from, context.scopes);
            const auto* target = name.empty() ? nullptr
                : context.scopes.lookup(name, context.scopes.at(*from->declaring_statement));
            if (target == nullptr || target == from || !state.locals.contains(target)) break;
            auto read = use;
            read.role = mention_role::read;
            read.passes = read.unmoved = false;
            result[target].push_back(std::move(read));
            from = target;
        }
    }, &context.expressions);
    return result;
}

// A deferred local that is not yet initialized.
auto is_pending(const local_state& local) -> bool {
    return local.deferred && local.initialization != initialization_state::initialized;
}

// Experiment `use-after-move`: reports a use in `statement` of `local`,
// moved on some path reaching it, once per move: as `move-in-loop` when the
// move reached it from the previous iteration of a loop.
auto report_moved_use(const scope_entry& entry, const local_state& local, source_span at,
                      bool consumes, const analysis_context& context) -> void {
    if (local.carried && context.first_report(entry, "moved-use", *local.carried, true)) {
        context.loop_diagnostics->push_back({"move-in-loop", diagnostic_severity::error,
            *local.carried, local.name +
            " is moved inside a loop and is used moved-from on the next iteration"});
    }
    if (local.moved == move_state::not_moved ||
        !context.first_report(entry, "moved-use", local.moved_at)) {
        return;
    }
    const auto line = std::to_string(local.moved_at.begin.line);
    const auto verb = consumes ? std::string{"consumed"} : std::string{"moved"};
    const auto again = consumes ? " and is consumed again here" : " and is used here";
    if (local.moved == move_state::moved) {
        context.diagnostics.push_back({consumes ? "linear-consumed-twice" : "use-after-move",
            diagnostic_severity::error, at,
            local.name + " was " + verb + " on line " + line + again});
    }
    else {
        context.diagnostics.push_back({consumes ? "linear-consumed-twice" : "use-after-maybe-move",
            diagnostic_severity::error, at,
            local.name + " may have been " + verb + " on line " + line + again});
    }
}

// Experiment `use-after-move`: reports a use of a moved name in `text`, at the
// name's first mention, and records the moves and assignments the text makes,
// each at its mention; `at` is the statement, for a mention without a position. A name
// moved and used again on one path through a statement is reported, since
// the order of evaluation is unspecified. Under `linear`, assigning a linear
// value that is not consumed drops it.
auto analyze_moves(const parsed_expression& text, source_span statement_span,
                   const local_uses& uses, analysis_state& state,
                   const analysis_context& context, bool contract = false) -> void {
    if (!context.follows_moves()) return;
    for (const auto& [entry, local_uses] : uses) {
        if (!state.locals.at(entry).tracks_moves || local_uses.empty()) continue;
        auto& local = state.locals.edit(entry);
        const auto linear = local.linear_type != nullptr;
        const auto span_of = [&](const local_use& use) {
            return use.where().value_or(token_span(text, use.token, statement_span));
        };
        const auto at = span_of(*std::ranges::min_element(local_uses, {}, &local_use::token));
        const auto moving = std::ranges::find_if(local_uses, [&](const local_use& use) {
            auto access = move_access{};
            add_use(access, use, linear, contract);
            return access.moves > 0;
        });
        const auto moved_at = moving == local_uses.end()
            ? at : span_of(*moving);
        if (std::any_of(local_uses.begin(), local_uses.end(),
                        [](const local_use& use) { return use.unmoved; }) &&
            context.first_report(*entry, "linear-not-consumed", at)) {
            const auto deferred = context.unmoved != nullptr && context.unmoved->contains(entry);
            const auto reason = !deferred && local.refers
                ? local.name + " refers into its let-else value"
                : std::string{deferred ? "a defer body" : "a loop"} + " does not move " +
                    local.name + ", which is declared outside it";
            context.diagnostics.push_back({"linear-not-consumed", diagnostic_severity::error,
                at, reason + ", so passing it on does not consume it - write 'move " +
                    local.name + "'"});
        }
        auto pointers = std::vector<const local_use*>{};
        for (const auto& use : local_uses) pointers.push_back(&use);
        const auto paths = move_accesses(pointers, linear, contract);
        const auto any = [&](const auto& test) {
            return std::any_of(paths.begin(), paths.end(), test);
        };
        const auto moves = any([](const move_access& path) { return path.moves > 0; });
        if (any([](const move_access& path) { return path.moves + path.reads > 0; })) {
            report_moved_use(*entry, local, at, linear && moves, context);
        }
        const auto repeated = std::ranges::find_if(local_uses, [&](const local_use& use) {
            return use.repeated &&
                (use.role == mention_role::moved || (linear && !contract && use.passes));
        });
        if (repeated != local_uses.end() && context.first_report(*entry, "same-statement", at)) {
            context.diagnostics.push_back({linear ? "linear-consumed-twice" : "move-in-loop",
                diagnostic_severity::error, at, local.name +
                (linear ? " is consumed" : " is moved") + " in a comprehension, whose guard "
                "and value are evaluated once per element"});
        }
        if (any([](const move_access& path) {
                return path.moves > 0 && path.moves + path.reads > 1;
            }) &&
            context.first_report(*entry, "same-statement", at)) {
            const auto twice = linear &&
                any([](const move_access& path) { return path.moves > 1; });
            context.diagnostics.push_back({twice ? "linear-consumed-twice" : "use-after-move",
                diagnostic_severity::error, at, local.name +
                (twice ? " is consumed twice in the same statement"
                       : " is moved and used again in the same statement")});
        }
        if (linear && local.moved != move_state::moved &&
            local.initialization == initialization_state::initialized &&
            any([](const move_access& path) { return path.assigned && path.moves == 0; }) &&
            context.first_report(*entry, "linear-overwritten", at)) {
            context.diagnostics.push_back({"linear-not-consumed", diagnostic_severity::error,
                at, local.linear_type->name + " " + local.name +
                " is assigned before it is consumed"});
        }
        // The state after the statement joins its paths.
        auto after = std::optional<move_state>{};
        for (const auto& path : paths) {
            const auto state = path.assigned ? move_state::not_moved
                : path.moves > 0             ? move_state::moved
                                             : local.moved;
            after = !after || *after == state ? state : move_state::maybe_moved;
        }
        if (any([](const move_access& path) { return path.moves > 0 && !path.assigned; })) {
            local.moved_at = moved_at;
        }
        if (std::all_of(paths.begin(), paths.end(), [](const move_access& path) {
                return path.assigned || path.moves > 0; })) {
            local.carried.reset();
        }
        local.moved = *after;
    }
}

auto analyze_statements(const std::vector<std::unique_ptr<statement>>& statements,
                        analysis_state& state, const analysis_context& context, int loop_depth,
                        const source_span* body_end = nullptr) -> void;

auto report_uninitialized(const local_state& local, std::vector<diagnostic>& diagnostics)
    -> void {
    if (!local.deferred || local.initialization == initialization_state::initialized ||
        local.reported) {
        return;
    }
    diagnostics.push_back({
        "use-before-initialization", diagnostic_severity::error, local.declaration,
        described(local) +
            (local.initialization == initialization_state::partial ||
                     local.initialized_before_leaving
                ? " must be initialized on every path" : " is never initialized") +
            out_hint(local)});
}

// Reports and removes the locals of `inner` that a nested body declared after `outer`.
auto close_scope(const analysis_state& outer, analysis_state& inner,
                 const analysis_context& context) -> void {
    for (const auto* entry : local_map::differences(outer.locals, inner.locals)) {
        const auto* local = inner.locals.find(entry);
        if (local == nullptr || outer.locals.contains(entry)) continue;
        report_uninitialized(*local, context.diagnostics);
        // A path that leaves by a jump was checked at the jump.
        if (!inner.leaves) report_unconsumed(*entry, *local, context);
        inner.locals.erase(entry);
    }
}

// Analyzes a nested body from `before`.
auto analyze_branch(const std::vector<std::unique_ptr<statement>>& statements,
                    const analysis_state& before, const analysis_context& context,
                    int loop_depth) -> analysis_state {
    auto result = before;
    analyze_statements(statements, result, context, loop_depth);
    close_scope(before, result, context);
    return result;
}

auto leave_function(analysis_state& state, source_span at, const analysis_context& context,
                    bool end = false, const scope_entry* returned_name = nullptr) -> void;

// Experiment `try-operator`: the token ranges of the operands of the `?` in
// `text`, in the order they are hoisted: inner operands first, then left to
// right.
// The tokens [first, last) of the text at `prefix`, the token indices of a
// string and an interpolation's ordinal in it from the outermost text, as
// `mention::path`.
struct token_range final {
    std::vector<std::size_t> prefix;
    std::size_t first = 0;
    std::size_t last = 0;

    [[nodiscard]] auto contains(const std::vector<std::size_t>& path) const -> bool {
        return path.size() > prefix.size() &&
            std::equal(prefix.begin(), prefix.end(), path.begin()) &&
            path[prefix.size()] >= first && path[prefix.size()] < last;
    }
};

// The operands of the `?`s of `node`, in the order they are hoisted: those
// within an operand, and in the interpolations of a string, first.
auto question_operands(const expression_text& text, const expression& node,
                       const std::vector<std::size_t>& prefix,
                       std::vector<token_range>& result) -> void {
    for (const auto& child : node.children) question_operands(text, child, prefix, result);
    if (node.kind == expression_kind::literal) {
        for (auto index = node.first; index < node.last; ++index) {
            if (text.tokens[index].kind != expression_token_kind::string) continue;
            const auto nested = interpolated_expressions(text.tokens[index].text);
            for (auto ordinal = std::size_t{0}; ordinal < nested.size(); ++ordinal) {
                auto path = prefix;
                path.insert(path.end(), {index, ordinal});
                const auto parsed = parse_expression_text(nested[ordinal], true);
                question_operands(parsed, parsed.root, path, result);
            }
        }
    }
    if (node.kind == expression_kind::postfix && text.tokens[node.op].text == "?" &&
        !node.children.empty()) {
        result.push_back({prefix, node.children.front().first, node.children.front().last});
    }
}

// `uses`, the uses of `text`, in the order they are evaluated. Under
// `try-operator`, each operand of a `?` is evaluated before the rest of its
// statement, in the order the operands are hoisted, and the function may
// return after each one: the uses in each operand, outside the operands
// within it, and then the uses outside every operand.
auto evaluation_groups(const parsed_expression& text, local_uses uses,
                       const analysis_context& context) -> std::vector<local_uses> {
    auto operands = std::vector<token_range>{};
    if (context.try_operator) question_operands(text.tree(), text.tree().root, {}, operands);
    if (operands.empty()) return {std::move(uses)};
    auto result = std::vector<local_uses>(operands.size() + 1);
    for (const auto& [entry, list] : uses) {
        for (const auto& use : list) {
            const auto operand = std::find_if(operands.begin(), operands.end(),
                [&](const auto& range) { return range.contains(use.path); });
            result[static_cast<std::size_t>(operand - operands.begin())][entry].push_back(use);
        }
    }
    return result;
}

// Records the moves of `uses`, the uses of `text`, which `statement` evaluates.
auto analyze_text_moves(const statement& statement, const parsed_expression& text,
                        local_uses uses, analysis_state& state, const analysis_context& context,
                        bool contract = false) -> void {
    const auto groups = evaluation_groups(text, std::move(uses), context);
    for (auto index = std::size_t{0}; index < groups.size(); ++index) {
        analyze_moves(text, statement.span, groups[index], state, context, contract);
        if (index + 1 < groups.size()) {
            auto early = state;
            leave_function(early, statement.span, context);
        }
    }
}

// Reports `local`, the local of `entry`, passed as `out` twice in `text`.
auto report_repeated_out(const scope_entry& entry, const local_state& local,
                         const std::vector<local_use>& uses, const parsed_expression& text,
                         source_span fallback, const analysis_context& context) -> void {
    const auto* twice = repeated_out(uses);
    if (twice == nullptr) return;
    const auto at = twice->where().value_or(token_span(text, twice->token, fallback));
    if (context.first_report(entry, "out-argument-twice", at)) {
        context.diagnostics.push_back({"out-argument-twice", diagnostic_severity::error, at,
            local.name + " is passed as 'out' more than once in one expression"});
    }
}

// How a statement evaluates a text.
enum class text_kind : std::uint8_t {
    statement,    // an expression statement, where `name = value` may construct
    initializer,  // of a value, which a whole name passes on
    condition,
    other,
};

// Analyzes the initializations and reads of `uses`, uses of `text`, which
// `statement` evaluates at `point`. Outside an expression statement, only
// `out` arguments initialize a deferred local.
auto analyze_initialization(const statement& statement, const parsed_expression& text,
                            const local_uses& uses, analysis_state& state,
                            const analysis_context& context, int loop_depth, text_kind kind,
                            scope_point point) -> void {
    const auto constructs = kind == text_kind::statement;
    const auto condition = kind == text_kind::condition;
    auto initialized = std::vector<local_state*>{};
    auto initialized_entries = std::vector<const scope_entry*>{};
    auto positions = std::vector<std::size_t>{};
    for (const auto& [entry, local_uses] : uses) {
        auto& local = state.locals.edit(entry);
        const auto at = [&](std::size_t token) { return token_span(text, token, statement.span); };
        // An assignment that constructs `local` on some paths only.
        const auto report_mixed = [&](std::size_t token) {
            report_once(local, context.diagnostics, "use-before-initialization", at(token),
                described(local) + " cannot be initialized here, where it is "
                    "initialized on some paths only");
        };
        // A defer body is analyzed on each path that leaves its block, and an
        // assignment in it constructs on all of them or none.
        if (!is_pending(local)) {
            if (local.deferred && constructs) {
                const auto access = initialization_access_of(local_uses, text.tree());
                if (access.assignment &&
                    context.assignments->insert({statement.id, access.assigned}).second) {
                    const auto& constructions = context.plan.constructions[statement.id];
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
            report_once(local, context.diagnostics, "initialization-in-loop", at(access.position),
                described(local) + " cannot be initialized inside a comprehension, whose guard "
                "and value are evaluated once per element");
        }
        else if (access.assignment || access.out_argument) {
            if (loop_depth > local.loop_depth) {
                report_once(local, context.diagnostics, "initialization-in-loop", at(access.position),
                    described(local) + " cannot be initialized inside a loop");
            }
            else if (local.initialization == initialization_state::uninitialized) {
                initialized.push_back(&local);
                initialized_entries.push_back(entry);
                positions.push_back(access.position);
                // A statement analyzed again, in a loop or a defer body, constructs once.
                auto& constructions = context.plan.constructions[statement.id];
                if (access.assignment &&
                    context.assignments->contains({statement.id, access.assigned})) {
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
            report_once(local, context.diagnostics, "use-before-initialization",
                read_at, described(local) +
                    " cannot be initialized here, where it is initialized on some paths only");
        }
        else if (access.read) {
            report_once(local, context.diagnostics, "use-before-initialization",
                read_at, described(local) + " is used " +
                    (condition ? "in a condition " : "") + "before it was initialized" +
                    out_hint(local));
        }
        else if (access.conditional_out && !access.assignment && !access.out_argument) {
            if (loop_depth > local.loop_depth) {
                report_once(local, context.diagnostics, "initialization-in-loop",
                    at(access.position),
                    described(local) + " cannot be initialized inside a loop");
            }
            else if (local.initialization == initialization_state::uninitialized) {
                local.initialization = initialization_state::partial;
                local.conditional_out = true;
            }
        }
    }
    // The deferred locals of one block are initialized in declaration order,
    // which their destruction reverses, and so are `out` parameters, which the
    // caller owns; named return values are not ordered.
    const auto ordered_together = [](const scope_entry& first_entry, const local_state& first,
                                     const scope_entry& second_entry, const local_state& second) {
        return !first.named_return && !second.named_return && first.returned == second.returned &&
            first_entry.scope == second_entry.scope;
    };
    for (auto index = std::size_t{0}; index < initialized.size(); ++index) {
        const auto* later = initialized[index];
        for (const auto* entry : state.locals.ordered_before(later->declaration.begin)) {
            auto& local = state.locals.edit(entry);
            if (std::find(initialized.begin(), initialized.end(), &local) != initialized.end() ||
                !ordered_together(*entry, local, *initialized_entries[index], *later) ||
                !names(context.scopes, entry, local, point)) {
                continue;
            }
            report_once(local, context.diagnostics, "initialization-order",
                token_span(text, positions[index], statement.span),
                described(local) + " must be initialized before " + later->name +
                " (local variables must be initialized in the order they are declared)");
        }
    }
    // Locals initialized by one statement are initialized in the order of
    // evaluation, taken as left to right where it is unsequenced.
    const auto initialized_before = [&](std::size_t first, std::size_t second) {
        return evaluated_before(text.tree(), first, second, false) ||
            (first < second && !evaluated_before(text.tree(), second, first, false));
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
            report_once(*initialized[earlier], context.diagnostics, "initialization-order",
                token_span(text, positions[later], statement.span),
                described(*initialized[earlier]) +
                " must be initialized before " + initialized[later]->name +
                " (local variables must be initialized in the order they are declared)");
        }
    }
    for (const auto* entry : initialized_entries) {
        state.locals.edit(entry).initialization = initialization_state::initialized;
    }
}

// Analyzes `text`, which `statement` evaluates at `point`, in the order of
// `evaluation_groups`.
auto analyze_expression(const statement& statement, const parsed_expression& text,
                        analysis_state& state, const analysis_context& context, int loop_depth,
                        text_kind kind, scope_point point) -> void {
    auto uses = uses_of_locals(text, state, context, point, kind == text_kind::initializer,
                               loop_depth, context.member_initializations != nullptr &&
                                   context.member_initializations->contains(statement.id));
    for (const auto& [entry, local_uses] : uses) {
        report_repeated_out(*entry, state.locals.at(entry), local_uses, text, statement.span,
                            context);
    }
    const auto groups = evaluation_groups(text, std::move(uses), context);
    for (auto index = std::size_t{0}; index < groups.size(); ++index) {
        analyze_moves(text, statement.span, groups[index], state, context);
        analyze_initialization(statement, text, groups[index], state, context, loop_depth, kind,
                               point);
        if (index + 1 < groups.size()) {
            auto early = state;
            leave_function(early, statement.span, context);
        }
    }
}

// Initializes, in `when_true` and `when_false`, the deferred locals that
// `condition`, evaluated by `statement` from `entered`, passes as `out`
// arguments evaluated whenever it is true or false, as in
// `if ok && parse(out n) { use(n); }`.
auto initialize_on_outcome(const statement& statement, const parsed_expression& condition,
                           const analysis_state& entered, analysis_state& when_true,
                           analysis_state& when_false, const analysis_context& context) -> void {
    const auto point = context.scopes.at(statement);
    for (const auto& [entry, uses] : uses_of_locals(condition, entered, context, point, false)) {
        const auto& local = when_true.locals.at(entry);
        if (entered.locals.at(entry).initialization != initialization_state::uninitialized ||
            local.initialization != initialization_state::partial || !local.conditional_out ||
            local.reported) {
            continue;
        }
        for (auto [state, outcome] : {std::pair{&when_true, true}, {&when_false, false}}) {
            if (std::any_of(uses.begin(), uses.end(), [&](const local_use& use) {
                    return use.role == mention_role::out &&
                        evaluated_on_outcome(condition.tree(), use.token, outcome);
                })) {
                auto& initialized = state->locals.edit(entry);
                initialized.initialization = initialization_state::initialized;
                initialized.conditional_out = false;
            }
        }
    }
}

// Reports a read in `texts`, the texts of a contract, of a deferred local
// that is not yet initialized. A contract may not be evaluated, so its `out`
// arguments do not initialize, and its mentions never consume a linear value.
auto check_reads(const statement& statement, const std::vector<const parsed_expression*>& texts,
                 analysis_state& state, const analysis_context& context) -> void {
    const auto point = context.scopes.at(statement);
    // The first read of each local.
    auto reads = std::map<const scope_entry*, source_span>{};
    for (const auto* text : texts) {
        const auto uses = uses_of_locals(*text, state, context, point, false);
        analyze_text_moves(statement, *text, uses, state, context, true);
        for (const auto& [entry, local_uses] : uses) {
            report_repeated_out(*entry, state.locals.at(entry), local_uses, *text,
                                statement.span, context);
            const auto access = initialization_access_of(local_uses, text->tree());
            if (access.read) {
                reads.try_emplace(entry, access.read_span().value_or(
                    token_span(*text, access.read_position, statement.span)));
            }
        }
    }
    for (const auto& [entry, at] : reads) {
        auto& local = state.locals.edit(entry);
        if (is_pending(local)) {
            report_once(local, context.diagnostics, "use-before-initialization", at,
                described(local) + " is used before it was initialized" +
                    out_hint(local));
        }
    }
}

// Runs the defer bodies registered after the first `registered`, in reverse
// order, on a path that leaves their blocks. While one runs, it and the later
// ones are not registered. A throw from one terminates the program, so it
// reaches no handler.
auto run_defers(analysis_state& state, std::size_t registered, const analysis_context& context)
    -> void {
    const auto pending = std::vector(context.defers->begin() + static_cast<std::ptrdiff_t>(registered),
                                     context.defers->end());
    auto body_context = context;
    body_context.throws = nullptr;
    for (auto index = pending.size(); index-- > 0;) {
        context.defers->resize(registered + index);
        const auto& [defer, loop_depth] = pending[index];
        const auto outer = state.locals;
        body_context.unmoved = &outer;
        state = analyze_branch(defer->as<statement::block_form>().body, state, body_context,
                               loop_depth);
    }
    context.defers->insert(context.defers->end(), pending.begin(), pending.end());
}

// A path that returns from the function at `at`, after evaluating the
// returned value: an `out` parameter or named return value must be
// initialized, a named return value is read, the defers run, `return name;`
// consumes `returned_name`, and each linear value must have been consumed.
// The defers see the name intact, since such a return copies a name a defer
// mentions. With `end`, the path falls off the end of the body, and an
// uninitialized one is reported at its declaration.
auto leave_function(analysis_state& state, source_span at, const analysis_context& context,
                    bool end, const scope_entry* returned_name) -> void {
    const auto report_pending = [&](bool named_returns) {
        for (const auto* entry : state.locals.marked(local_map::returned)) {
            const auto& found = state.locals.at(entry);
            if (found.named_return != named_returns || !is_pending(found)) continue;
            auto& local = state.locals.edit(entry);
            if (end) report_uninitialized(local, context.diagnostics);
            else report_once(local, context.diagnostics, "use-before-initialization", at,
                             local.name + " must be initialized before 'return'" +
                                 out_hint(local));
            local.reported = true;
        }
    };
    report_pending(true);
    if (context.follows_moves()) {
        for (const auto* entry : state.locals.marked(local_map::named_return_moves)) {
            report_moved_use(*entry, state.locals.at(entry), at, false, context);
        }
    }
    run_defers(state, 0, context);
    if (context.postcondition_reads != nullptr && context.follows_moves()) {
        for (const auto& [entry, mention] : *context.postcondition_reads) {
            const auto* found = state.locals.find(entry);
            if (found != nullptr && found->tracks_moves) {
                report_moved_use(*entry, *found, mention, false, context);
            }
        }
    }
    // The defers may initialize an `out` parameter, which is the caller's.
    report_pending(false);
    if (const auto* found = state.locals.find(returned_name);
        found != nullptr && found->tracks_moves) {
        auto& local = state.locals.edit(returned_name);
        local.moved = move_state::moved;
        local.moved_at = at;
    }
    report_unconsumed(state, context, 0);
    state.leaves = true;
}

// The paths of one pass over a loop: to its next iteration, and out of it.
struct loop_paths final {
    analysis_state next;
    std::vector<analysis_state> exits;
};

// Analyzes an iteration of `loop`, the form of `statement`, from `entry`.
auto analyze_iteration(const statement& statement, const statement::loop_form& loop,
                       analysis_state entry, const analysis_context& context, int loop_depth)
    -> loop_paths {
    const auto point = context.scopes.at(statement);
    context.loops->push_back({loop.label, loop_depth + 1, context.defers->size(), {}, {}});
    if (statement.kind == statement_kind::while_statement) {
        analyze_expression(statement, loop.condition, entry, context, loop_depth + 1,
                           text_kind::other, point);
    }
    auto body = entry;
    if (loop.range_parameter) {
        if (const auto* parameter = context.scopes.declared_as(*loop.range_parameter)) {
            declare(body, *parameter, loop_depth + 1, context);
        }
    }
    declare_bindings(body, loop.bindings, loop_depth + 1, context);
    analyze_statements(loop.body, body, context, loop_depth + 1);
    auto frame = std::move(context.loops->back());
    context.loops->pop_back();
    auto next = std::vector<const analysis_state*>{&body};
    for (const auto& path : frame.continues) next.push_back(&path);
    auto result = loop_paths{join(body, next), std::move(frame.breaks)};
    // A next clause may be an assignment, as an expression statement may.
    analyze_expression(statement, loop.next, result.next, context, loop_depth + 1,
                       text_kind::statement, point);
    if (statement.kind == statement_kind::do_statement) {
        analyze_expression(statement, loop.condition, result.next, context, loop_depth + 1,
                           text_kind::other, point);
    }
    close_scope(entry, body, context);
    // A while loop's condition may end it before its body, and a for loop
    // may have no iteration; a do loop runs its body at least once. A loop
    // whose condition is `true` or `(true)` ends only by a `break`, so its
    // condition's paths leave as the paths through a body that returns do.
    const auto& condition = loop.condition.tree().tokens;
    const auto middle = condition.size() / 2;
    auto endless = statement.kind != statement_kind::for_statement &&
        condition.size() % 2 == 1 && condition[middle].text == "true";
    for (auto at = std::size_t{0}; endless && at < middle; ++at) {
        endless = condition[at].text == "(" && condition[condition.size() - 1 - at].text == ")";
    }
    auto repeated = result.next;
    entry.leaves = entry.leaves || endless;
    repeated.leaves = repeated.leaves || endless;
    if (statement.kind != statement_kind::do_statement) result.exits.push_back(std::move(entry));
    result.exits.push_back(std::move(repeated));
    return result;
}

// Analyzes `statements` from `state`. With `body_end`, they are a function
// body, whose end returns.
auto analyze_statements(const std::vector<std::unique_ptr<statement>>& statements,
                        analysis_state& state, const analysis_context& context, int loop_depth,
                        const source_span* body_end)
    -> void {
    const auto registered = context.defers->size();
    // Records, inside a try block, a state in which the current statement may
    // throw: the state now, with the initializations made since `from`, by
    // default the state before the statement, undone, since a throw undoes
    // them (an `out` argument's object is destroyed, and an assignment
    // constructs last), and the moves made since then possibly made, and then
    // the defers registered inside the try block run. A path that leaves by an exception is not checked, so their
    // diagnostics are dropped.
    auto before = std::optional<analysis_state>{};
    const auto record_throw = [&](const analysis_state* from = nullptr) {
        if (context.throws == nullptr) return;
        auto thrown = state;
        thrown.leaves = false;
        // A local the statement leaves as it was is restored as it is.
        const auto& restored = from ? *from : *before;
        for (const auto* entry : local_map::differences(state.locals, restored.locals)) {
            const auto* found = restored.locals.find(entry);
            if (found == nullptr || !thrown.locals.contains(entry)) continue;
            auto& local = thrown.locals.edit(entry);
            local.initialization = found->initialization;
            local.conditional_out = found->conditional_out;
            merge_moves(local, *found);
        }
        if (context.defers->size() > context.throw_defers) {
            auto dropped = std::vector<diagnostic>{};
            const auto unwinding = analysis_context{dropped, context.plan, context.scopes,
                context.expressions, context.callees, context.use_after_move,
                context.try_operator, context.loops, context.defers, context.linear_types,
                context.reported, context.assignments,
                context.loop_diagnostics != nullptr ? context.loop_diagnostics : &dropped};
            run_defers(thrown, context.throw_defers, unwinding);
            thrown.leaves = false;
        }
        context.throws->push_back(std::move(thrown));
    };
    for (const auto& statement_ptr : statements) {
        const auto& statement = *statement_ptr;
        if (context.throws != nullptr) before = state;
        const auto point = context.scopes.at(statement);
        // A defer body runs when a path leaves the block.
        if (statement.kind == statement_kind::defer_statement) {
            context.defers->emplace_back(&statement, loop_depth);
            continue;
        }
        const auto* declaration_form = std::get_if<statement::declaration_form>(&statement.form);
        if (declaration_form && declaration_form->declaration) {
            const auto& declaration = *declaration_form->declaration;
            if (declaration.kind != declaration_kind::object || declaration.is_alias) continue;
            if (!declaration.initializer.empty()) {
                analyze_expression(statement, declaration.initializer, state,
                                   context, loop_depth, text_kind::initializer, point);
                record_throw();
            }
            // A let-else `else` block leaves the scope.
            if (declaration_form->is_let_else) {
                static_cast<void>(analyze_branch(declaration_form->else_body, state, context,
                                                 loop_depth));
            }
            if (const auto* entry = context.scopes.declared_by(statement)) {
                declare(state, *entry, loop_depth, context);
            }
        }
        else if (const auto* destructuring =
                     std::get_if<statement::destructuring_form>(&statement.form)) {
            analyze_expression(statement, destructuring->initializer, state,
                               context, loop_depth, text_kind::other, point);
            record_throw();
            if (destructuring->is_let_else) {
                static_cast<void>(analyze_branch(destructuring->else_body, state, context,
                                                 loop_depth));
            }
            declare_bindings(state, destructuring->bindings, loop_depth, context);
        }
        else if (const auto* block = std::get_if<statement::block_form>(&statement.form)) {
            // The parameters are locals of the body.
            const auto outer = state;
            for (const auto& parameter : block->parameters) {
                const auto at = context.scopes.at(parameter);
                const auto passing = parameter.value.passing;
                analyze_expression(statement, parameter.initializer, state, context, loop_depth,
                    passing == passing_style::copy || passing == passing_style::move ||
                            passing == passing_style::forward
                        ? text_kind::initializer : text_kind::other,
                    at);
                if (const auto* entry = context.scopes.declared_as(parameter.value)) {
                    declare(state, *entry, loop_depth, context);
                }
            }
            if (!block->parameters.empty()) record_throw();
            // A handler starts from each state in which the try block may
            // throw, which may also reach an enclosing try block.
            auto throws = std::vector<analysis_state>{};
            auto body_context = context;
            if (!block->handlers.empty()) {
                body_context.throws = &throws;
                body_context.throw_defers = context.defers->size();
            }
            auto paths = std::vector<analysis_state>{};
            paths.push_back(analyze_branch(block->body, state, body_context, loop_depth));
            if (context.throws != nullptr && !block->handlers.empty()) {
                context.throws->insert(context.throws->end(), throws.begin(), throws.end());
            }
            auto thrown = std::vector<const analysis_state*>{};
            for (const auto& path : throws) thrown.push_back(&path);
            if (thrown.empty()) thrown.push_back(&state);
            const auto throwing = join(state, thrown);
            for (const auto& handler : block->handlers) {
                auto caught = throwing;
                if (const auto* entry = context.scopes.declared_as(handler.caught)) {
                    declare(caught, *entry, loop_depth, context);
                }
                paths.push_back(analyze_branch(handler.body, caught, context, loop_depth));
                close_scope(state, paths.back(), context);
            }
            auto reached = std::vector<const analysis_state*>{};
            for (const auto& path : paths) reached.push_back(&path);
            state = join(state, reached);
            if (!block->parameters.empty()) close_scope(outer, state, context);
        }
        else if (const auto* loop = std::get_if<statement::loop_form>(&statement.form)) {
            // A range is evaluated once, before the loop.
            if (statement.kind == statement_kind::for_statement) {
                analyze_expression(statement, loop->condition, state, context, loop_depth,
                                   text_kind::other, point);
                record_throw();
            }
            const auto entered = state;
            const auto thrown = context.throws != nullptr ? context.throws->size() : 0;
            auto paths = analyze_iteration(statement, *loop, state, context, loop_depth);
            // A second pass, from the paths that reach the loop and its next
            // iteration, finds the uses of a move made in the previous one. A
            // pass reaches the state that more passes would, since each name
            // is either set on a path or left as it was, so inside the second
            // pass of an enclosing loop, whose first pass ran this loop's
            // second, one pass is enough.
            auto carries = false;
            if (context.follows_moves() && context.loop_diagnostics == nullptr) {
                // A local the iteration leaves as it was is not carried.
                for (const auto* entry : local_map::differences(state.locals, paths.next.locals)) {
                    const auto* before = state.locals.find(entry);
                    if (before == nullptr) continue;
                    const auto& local = paths.next.locals.at(entry);
                    if (local.tracks_moves && local.moved != move_state::not_moved &&
                        (before->moved == move_state::not_moved ||
                         !same_position(before->moved_at, local.moved_at))) {
                        auto& carried = paths.next.locals.edit(entry);
                        carried.carried = carried.moved_at;
                        carries = true;
                    }
                }
            }
            if (carries) {
                auto dropped = std::vector<diagnostic>{};
                auto again = analysis_context{dropped, context.plan, context.scopes,
                    context.expressions, context.callees, context.use_after_move,
                    context.try_operator, context.loops, context.defers, context.linear_types,
                    context.reported, context.assignments, &context.diagnostics};
                again.throws = context.throws;
                again.throw_defers = context.throw_defers;
                paths = analyze_iteration(statement, *loop, join(state, {&state, &paths.next}),
                                          again, loop_depth);
            }
            auto exits = std::vector<const analysis_state*>{};
            for (const auto& path : paths.exits) exits.push_back(&path);
            auto after = join(state, exits);
            // A path that ends the loop or throws out of it leaves it.
            const auto leave_loop = [&](analysis_state& path) {
                auto carried = path.locals.marked(local_map::carried_move);
                const auto before = state.locals.marked(local_map::carried_move);
                carried.insert(carried.end(), before.begin(), before.end());
                for (const auto* entry : carried) {
                    if (path.locals.contains(entry) && state.locals.contains(entry)) {
                        path.locals.edit(entry).carried = state.locals.at(entry).carried;
                    }
                }
            };
            leave_loop(after);
            if (context.throws != nullptr) {
                for (auto index = thrown; index < context.throws->size(); ++index) {
                    leave_loop((*context.throws)[index]);
                }
            }
            state = std::move(after);
            record_throw(&entered);
        }
        else if (const auto* branch = std::get_if<statement::if_form>(&statement.form)) {
            const auto entered = state;
            analyze_expression(statement, branch->condition, state, context, loop_depth,
                               text_kind::condition, point);
            record_throw();
            auto bound = state;
            auto otherwise = state;
            initialize_on_outcome(statement, branch->condition, entered, bound, otherwise,
                                  context);
            declare_bindings(bound, branch->bindings, loop_depth, context);
            auto then_state = analyze_branch(branch->body, bound, context, loop_depth);
            close_scope(state, then_state, context);
            const auto else_state = analyze_branch(branch->else_body, otherwise, context,
                                                   loop_depth);
            // Branches that both leave meet at no join.
            if (!then_state.leaves || !else_state.leaves) {
                check_branch_initialization(state, then_state.leaves ? else_state : then_state,
                                            else_state.leaves ? then_state : else_state,
                                            statement.span, context.diagnostics);
            }
            state = join(state, {&then_state, &else_state});
        }
        else if (statement.kind == statement_kind::expression ||
                 statement.kind == statement_kind::discard_statement) {
            const auto& text = statement.as<statement::expression_form>().text;
            analyze_expression(statement, text, state, context, loop_depth, text_kind::statement,
                               point);
            record_throw();
            const auto& tokens = text.tree().tokens;
            // A path that throws, or calls a function that does not return,
            // needs no local initialized.
            if ((!tokens.empty() && tokens.front().text == "throw") ||
                calls_no_return(text.tree(), context.callees.types().no_return_functions(),
                                [&](std::string_view name) {
                                    const auto* found = context.scopes.lookup(name, point);
                                    return found != nullptr &&
                                        context.scopes.resolve(*found)->kind !=
                                            scope_model::entry_kind::using_name;
                                })) {
                state.leaves = true;
                for (const auto* entry : state.locals.marked(local_map::not_initialized)) {
                    state.locals.edit(entry).initialization = initialization_state::initialized;
                }
            }
        }
        else if (statement.kind == statement_kind::break_statement ||
                 statement.kind == statement_kind::continue_statement) {
            if (!context.loops->empty()) {
                const auto& label = statement.as<statement::jump_form>().label;
                auto found = std::find_if(context.loops->rbegin(), context.loops->rend(),
                    [&](const loop_frame& frame) { return frame.label == label; });
                if (label.empty() || found == context.loops->rend()) {
                    found = context.loops->rbegin();
                }
                // The defers may analyze loops of their own, which add frames.
                const auto index = static_cast<std::size_t>(context.loops->rend() - found) - 1;
                run_defers(state, (*context.loops)[index].defers, context);
                auto& target = (*context.loops)[index];
                (statement.kind == statement_kind::break_statement ? target.breaks
                                                                   : target.continues)
                    .push_back(state);
                report_unconsumed(state, context, target.depth);
            }
            state.leaves = true;
        }
        else if (const auto* contract = std::get_if<statement::contract_form>(&statement.form)) {
            const auto group = contract_group_text(*contract);
            auto texts = std::vector<const parsed_expression*>{&group, &contract->condition,
                                                               &contract->message};
            for (const auto& flag : contract->flags) texts.push_back(&flag);
            check_reads(statement, texts, state, context);
            record_throw();
        }
        else if (statement.kind == statement_kind::return_statement) {
            const auto& text = statement.as<statement::expression_form>().text;
            analyze_expression(statement, text, state, context, loop_depth,
                               text_kind::initializer, point);
            record_throw();
            const auto* value = whole_expression(text.tree());
            leave_function(state, statement.span, context, false,
                           value != nullptr && is_single_name(*value)
                               ? context.scopes.lookup(text.tree().tokens[value->first].text, point)
                               : nullptr);
        }
    }
    if (!state.leaves && body_end != nullptr && context.returns_value) {
        context.diagnostics.push_back({"missing-return", diagnostic_severity::error, *body_end,
                                       "not every path returns a value"});
    }
    if (!state.leaves) {
        if (body_end != nullptr) leave_function(state, *body_end, context, true);
        else run_defers(state, registered, context);
    }
    context.defers->resize(registered);
}

auto report_uninitialized(const analysis_state& state, std::vector<diagnostic>& diagnostics)
    -> void {
    state.locals.for_each([&](const scope_entry*, const local_state& local) {
        report_uninitialized(local, diagnostics);
    });
}

// An expression body, evaluated once, initializes the `out` parameters it
// assigns or passes as `out` arguments on every path, and must not read one
// before. Unless it throws, it moves as `return body;` does, and returns.
auto analyze_expression_body(const ir_declaration& declaration, analysis_state& state,
                             const analysis_context& context) -> void {
    const auto point = context.scopes.inside(declaration.symbol);
    const auto& text = declaration.body;
    const auto& tokens = text.tree().tokens;
    const auto throws = !tokens.empty() && tokens.front().text == "throw";
    const auto at = token_span(text, 0, declaration.span);
    if (context.follows_moves() && !throws) {
        const auto groups = evaluation_groups(text, uses_of_locals(text, state, context, point,
                                                                   true), context);
        for (auto index = std::size_t{0}; index < groups.size(); ++index) {
            analyze_moves(text, at, groups[index], state, context);
            if (index + 1 < groups.size()) {
                auto early = state;
                leave_function(early, at, context);
            }
        }
    }
    for (const auto& [entry, uses] : uses_of_locals(text, state, context, point, false)) {
        auto& local = state.locals.edit(entry);
        report_repeated_out(*entry, local, uses, text, declaration.span, context);
        if (!is_pending(local)) continue;
        const auto access = initialization_access_of(uses, text.tree());
        if (access.read) {
            report_once(local, context.diagnostics, "use-before-initialization",
                        access.read_span().value_or(
                            token_span(text, access.read_position, declaration.span)),
                        described(local) + " is used before it was initialized" +
                            out_hint(local));
        }
        else if (access.assignment || access.out_argument) {
            local.initialization = initialization_state::initialized;
        }
        else if (access.conditional_out) {
            local.initialization = initialization_state::partial;
            local.conditional_out = true;
        }
    }
    // A body that throws needs no `out` parameter initialized.
    if (throws) {
        for (const auto* entry : state.locals.marked(local_map::not_initialized)) {
            state.locals.edit(entry).initialization = initialization_state::initialized;
        }
    }
    else if (context.follows_moves()) {
        const auto* value = whole_expression(text.tree());
        leave_function(state, at, context, true,
                       value != nullptr && is_single_name(*value)
                           ? context.scopes.lookup(tokens[value->first].text, point) : nullptr);
    }
}

// Whether every path through a function's block body must return a value:
// its result type is written, not deduced, and the body returns a value
// somewhere. `main` returns 0, and named return values are returned at the end.
auto returns_value(const ir_declaration& declaration) -> bool {
    const auto form = return_form_of(declaration);
    if (declaration.is_entry_point || declaration.is_generated ||
        !declaration.named_returns.empty() || !declaration.function_statements ||
        (form != return_form::declared && form != return_form::declared_forwarding)) {
        return false;
    }
    auto found = false;
    ir_detail::visit_statements(declaration.function_statements->statements,
        [&](const statement& value) {
            found = found || (value.kind == statement_kind::return_statement &&
                              !value.as<statement::expression_form>().text.empty());
        });
    return found;
}

// The locals of `state` that the checked postconditions of `declaration`
// read, apart from their captures, each with its first mention.
auto postcondition_reads(const ir_declaration& declaration, const analysis_state& state,
                         const analysis_context& context)
    -> std::vector<std::pair<const scope_entry*, source_span>> {
    auto result = std::vector<std::pair<const scope_entry*, source_span>>{};
    const auto point = context.scopes.inside(declaration.symbol);
    for (const auto& contract : declaration.contracts) {
        if (!contract.is_post || contract.group == "unevaluated") continue;
        const auto group = contract_group_text(contract);
        auto texts = std::vector<const parsed_expression*>{&contract.condition,
                                                           &contract.message, &group};
        for (const auto& flag : contract.flags) texts.push_back(&flag);
        for (const auto* text : texts) {
            for (const auto& [entry, uses] : uses_of_locals(*text, state, context, point, false)) {
                if (std::none_of(result.begin(), result.end(),
                                 [&](const auto& read) { return read.first == entry; })) {
                    result.emplace_back(entry, uses.front().where().value_or(
                        token_span(*text, uses.front().token, declaration.span)));
                }
            }
        }
    }
    return result;
}

// Reports a read of an `out` parameter or named return value in what the
// function evaluates on entry: a precondition, checked before the named
// return values are initialized, and the `x$` captures of a postcondition,
// taken after.
auto check_entry_contracts(const ir_declaration& declaration, analysis_state& state,
                           const analysis_context& context) -> void {
    auto point = context.scopes.inside(declaration.symbol);
    const auto none = statement_list{};
    // The named return values a default initializes.
    auto initialized = std::vector<const scope_entry*>{};
    for (const auto& statement : declaration.function_statements
                                     ? declaration.function_statements->statements : none) {
        const auto* form = std::get_if<statement::declaration_form>(&statement->form);
        if (form == nullptr || !form->declaration || !form->declaration->is_named_return) break;
        if (const auto* entry = context.scopes.declared_by(*statement)) {
            auto& local = declare(state, *entry, 0, context);
            if (local.initialization == initialization_state::initialized) {
                local.initialization = initialization_state::uninitialized;
                local.deferred = true;
                initialized.push_back(entry);
            }
        }
        point = context.scopes.at(*statement);
    }
    auto ordered = std::vector<const function_contract*>{};
    for (const auto& contract : declaration.contracts) {
        if (!contract.is_post) ordered.push_back(&contract);
    }
    const auto preconditions = ordered.size();
    for (const auto& contract : declaration.contracts) {
        if (contract.is_post) ordered.push_back(&contract);
    }
    const auto initialize = [&] {
        for (const auto* entry : initialized) {
            auto& local = state.locals.edit(entry);
            local.initialization = initialization_state::initialized;
            local.deferred = false;
        }
    };
    for (std::size_t index = 0; index < ordered.size(); ++index) {
        if (index == preconditions) initialize();
        const auto& contract = *ordered[index];
        if (contract.group == "unevaluated") continue;
        auto texts = std::vector<const parsed_expression*>{};
        if (contract.is_post) {
            for (const auto& capture : contract.captures) {
                texts.push_back(&capture.expression);
                report_copy_capture(capture.expression,
                                    token_span(capture.expression, 0, declaration.span), context);
            }
        }
        else {
            texts = {&contract.condition, &contract.message};
            for (const auto& flag : contract.flags) texts.push_back(&flag);
        }
        const auto group = contract_group_text(contract);
        texts.push_back(&group);
        for (const auto* text : texts) {
            for (const auto& [entry, uses] : uses_of_locals(*text, state, context, point, false)) {
                auto& local = state.locals.edit(entry);
                report_repeated_out(*entry, local, uses, *text, declaration.span, context);
                const auto access = initialization_access_of(uses, text->tree());
                if (access.read && is_pending(local)) {
                    report_once(local, context.diagnostics, "use-before-initialization",
                                access.read_span().value_or(
                                    token_span(*text, access.read_position, declaration.span)),
                                described(local) +
                                    " is used before it was initialized");
                }
            }
        }
    }
    if (preconditions == ordered.size()) initialize();
}


// The name a returned value refers into: the leading name of a chain of member
// accesses, subscripts, calls, postfix operators and `as` casts, which may
// return the value a `std::variant`, `std::any` or `std::optional` holds,
// through parentheses and `move` and `forward`, up to a postfix `*`, which
// dereferences and so leaves the name.
auto returned_value(const expression_text& tree, const expression* value) -> const expression* {
    while (value != nullptr &&
           (value->kind == expression_kind::call || value->kind == expression_kind::subscript ||
            value->kind == expression_kind::member ||
            (value->kind == expression_kind::is_as && tree.tokens[value->op].text == "as") ||
            (value->kind == expression_kind::postfix && tree.tokens[value->op].text != "*") ||
            (value->kind == expression_kind::argument && tree.tokens[value->op].text != "out") ||
            (value->kind == expression_kind::group && value->children.size() == 1))) {
        value = &value->children.front();
    }
    return value;
}

auto returned_name(const expression_text& tree, const expression* value) -> std::string_view {
    value = returned_value(tree, value);
    if (value == nullptr || value->kind != expression_kind::name ||
        tree.tokens[value->first].kind != expression_token_kind::identifier) {
        return {};
    }
    return tree.tokens[value->first].text;
}

auto returned_name(const parsed_expression& text) -> std::string_view {
    return returned_name(text.tree(), whole_expression(text.tree()));
}

// What a statement, range or catch parameter refers to: the initializer or
// range it names, looked up at `at`, or nothing for one that is an object of
// its own, a `copy` parameter not of a type visibly a reference, one
// constructed from a list `(x: T = (args))` or a caught exception.
struct parameter_referent final {
    const parsed_expression* text = nullptr;
    scope_point at;
};
using parameter_referents = std::map<const parameter*, parameter_referent>;

auto add_parameter_referents(const statement_list& statements, const scope_model& scopes,
                             parameter_referents& referents) -> void {
    for (const auto& statement_ptr : statements) {
        const auto& statement = *statement_ptr;
        if (const auto* block = std::get_if<statement::block_form>(&statement.form)) {
            for (const auto& parameter : block->parameters) {
                const auto at = scopes.at(parameter);
                referents[&parameter.value] =
                    (parameter.value.passing == passing_style::copy &&
                     !is_reference_type(parameter.value.type, scopes, at)) ||
                        constructs_from_list(parameter)
                    ? parameter_referent{} : parameter_referent{&parameter.initializer, at};
            }
            for (const auto& handler : block->handlers) referents[&handler.caught] = {};
        }
        else if (const auto* loop = std::get_if<statement::loop_form>(&statement.form);
                 loop != nullptr && loop->range_parameter) {
            const auto at = scopes.at(statement);
            referents[&*loop->range_parameter] =
                loop->range_parameter->passing == passing_style::copy &&
                    !is_reference_type(loop->range_parameter->type, scopes, at)
                ? parameter_referent{} : parameter_referent{&loop->condition, at};
        }
        for_each_nested_list(statement, [&](const statement_list& nested) {
            add_parameter_referents(nested, scopes, referents);
        });
    }
}

// The value that the local `entry` is bound to when it is a reference: a
// condition binding's subject, a let-else name's initializer, or the
// initializer of a local whose type is visibly a reference; else null.
auto bound_value(const scope_model::entry& entry, const scope_model& scopes)
    -> std::pair<const expression_text*, const expression*> {
    const auto& declaring = *entry.declaring_statement;
    if (const auto* condition = condition_of(declaring)) {
        const auto& tree = condition->tree();
        return {&tree, bound_subject(tree, tree.root, entry.name).first};
    }
    if (const auto* initializer = let_else_initializer(declaring)) {
        return {&initializer->tree(), whole_expression(initializer->tree())};
    }
    const auto* form = std::get_if<statement::declaration_form>(&declaring.form);
    if (form != nullptr && form->declaration && !form->declaration->initializer.empty() &&
        is_reference_type(form->declaration->type, scopes, scopes.at(declaring))) {
        const auto& tree = form->declaration->initializer.tree();
        return {&tree, whole_expression(tree)};
    }
    return {nullptr, nullptr};
}

// The name that the local `entry` refers into when it is a reference (see
// `bound_value`); else empty.
auto bound_name(const scope_model::entry& entry, const scope_model& scopes) -> std::string_view {
    const auto [tree, value] = bound_value(entry, scopes);
    return tree == nullptr ? std::string_view{} : returned_name(*tree, value);
}

// Whether a value returned from `function` that leads with `name`, looked up
// at `at`, refers into an object the function owns: a local or a `copy` or
// `move` parameter, and, with `reference`, an `in` parameter, which may be
// passed by value; `this` and a parameter whose type is visibly a reference
// are always the caller's object. A statement, range or catch parameter
// refers into what its referent does, except that, with `reference`, a typed
// `in` one not of a reference type is owned, as `cpp2::impl::in<T>` may be a
// copy, and so does a local that is a reference (`bound_name`); one bound to
// what names nothing, such as a literal, is owned. An invalid `at` is an
// expression body, which has no locals.
auto refers_into_function(std::string_view name, const ir_declaration& function,
                          const scope_model& scopes, scope_point at, bool reference,
                          const parameter_referents& referents = {},
                          std::set<const scope_model::entry*> followed = {}) -> bool;

// Whether a reference bound to `value` of `tree`, looked up at `at`, refers
// into an object `function` owns: what its leading name does
// (`refers_into_function`); for a dereference `p*`, the pointee, which is
// owned only where `p` is a local or statement parameter initialized with the
// address `x&` of an owned `x`; and for a value that names nothing, as a
// literal, the temporary it binds.
auto binds_into_function(const expression_text& tree, const expression* value,
                         const ir_declaration& function, const scope_model& scopes,
                         scope_point at, bool reference, const parameter_referents& referents,
                         std::set<const scope_model::entry*>& followed) -> bool {
    const auto* leading = returned_value(tree, value);
    if (leading == nullptr) return false;
    if (leading->kind == expression_kind::postfix) {
        const auto pointer = returned_name(tree, &leading->children.front());
        const auto* found = pointer.empty() || !at.valid() ? nullptr : scopes.lookup(pointer, at);
        if (found == nullptr || found->kind != scope_model::entry_kind::object ||
            found->is_static_or_alias || !followed.insert(found).second) {
            return false;
        }
        const parsed_expression* initializer = nullptr;
        auto point = scope_point{};
        if (const auto referent = referents.find(found->declared_parameter);
            referent != referents.end()) {
            initializer = referent->second.text;
            point = referent->second.at;
        }
        else if (const auto* form = found->declared_parameter != nullptr ||
                         found->declaring_statement == nullptr ? nullptr
                     : std::get_if<statement::declaration_form>(&found->declaring_statement->form);
                 form != nullptr && form->declaration) {
            initializer = &form->declaration->initializer;
            point = scopes.at(*found->declaring_statement);
        }
        const auto* address = initializer == nullptr || initializer->empty() ? nullptr
            : whole_expression(initializer->tree());
        return address != nullptr && address->kind == expression_kind::postfix &&
            initializer->tree().tokens[address->op].text == "&" &&
            refers_into_function(returned_name(*initializer), function, scopes, point, reference,
                                 referents, followed);
    }
    if (leading->kind != expression_kind::name ||
        tree.tokens[leading->first].kind != expression_token_kind::identifier) {
        return true;
    }
    return refers_into_function(tree.tokens[leading->first].text, function, scopes, at,
                                reference, referents, followed);
}

auto refers_into_function(std::string_view name, const ir_declaration& function,
                          const scope_model& scopes, scope_point at, bool reference,
                          const parameter_referents& referents,
                          std::set<const scope_model::entry*> followed) -> bool {
    if (name.empty()) return false;
    const auto* parameter = scopes.parameter_of(function.symbol, name);
    const auto* found = !at.valid() ? parameter : scopes.lookup(name, at);
    if (found == nullptr) return false;
    if (found == parameter) {
        if (is_this_parameter(*found->declared_parameter) ||
            is_reference_type(found->type, scopes, scopes.inside(function.symbol))) {
            return false;
        }
        const auto passing = found->declared_parameter->passing;
        const auto& type = found->declared_parameter->type;
        return (reference && passing == passing_style::in && !type.core().is_wildcard() &&
                !known_types::is_owning_standard(type)) ||
            passing == passing_style::copy ||
            passing == passing_style::move;
    }
    if (const auto referent = referents.find(found->declared_parameter);
        referent != referents.end()) {
        const auto& [text, point] = referent->second;
        const auto& declared = *referent->first;
        // Each referent is followed once, so `(a := a)` ends.
        return text == nullptr ||
            (reference && declared.passing == passing_style::in &&
             !declared.type.core().is_wildcard() &&
             !known_types::is_owning_standard(declared.type) &&
             !is_reference_type(declared.type, scopes, point)) ||
            (followed.insert(found).second &&
             binds_into_function(text->tree(), whole_expression(text->tree()), function, scopes,
                                 point, reference, referents, followed));
    }
    if (found->kind != scope_model::entry_kind::object || found->declaring_statement == nullptr ||
        found->is_static_or_alias) {
        return false;
    }
    const auto [tree, bound] = bound_value(*found, scopes);
    return tree == nullptr ||
        (followed.insert(found).second &&
         binds_into_function(*tree, bound, function, scopes,
                             scopes.at(*found->declaring_statement), reference, referents,
                             followed));
}

// Whether `value` is a call `f(args)` of a function not declared here whose
// arguments, at least one, are each an object `function` owns, as
// `std::max(a, b)` of `in` parameters, or a cast `x as T` of one, which may
// return a reference to one.
auto returns_owned_call(const expression_text& tree, const expression* value,
                        const ir_declaration& function, const scope_model& scopes,
                        scope_point at, const parameter_referents& referents) -> bool {
    if (value == nullptr) return false;
    const auto cast = value->kind == expression_kind::is_as &&
        tree.tokens[value->op].text == "as" && !value->children.empty();
    if (!cast && (value->kind != expression_kind::call || tree.tokens[value->op].text != "(" ||
                  value->children.size() < 2 ||
                  value->children.front().kind != expression_kind::name)) {
        return false;
    }
    const auto point = at.valid() ? at : scopes.inside(function.symbol);
    if (!cast &&
        scopes.lookup(name_spelling(tree, value->children.front()), point) != nullptr) {
        return false;
    }
    const auto arguments = cast ? std::span{value->children}.first(1)
                                : std::span{value->children}.subspan(1);
    return std::all_of(arguments.begin(), arguments.end(),
                       [&](const expression& argument) {
        auto followed = std::set<const scope_model::entry*>{};
        return binds_into_function(tree, &argument, function, scopes, at, true, referents,
                                   followed);
    });
}

// Whether the returned `value` of `tree` refers into an object `function`
// owns, as `refers_into_function` for its leading name; for an `inspect`,
// whether any alternative's value does, where a name the alternative binds
// refers into what the subject does.
auto returns_into_function(const expression_text& tree, const expression* value,
                           const ir_declaration& function, const scope_model& scopes,
                           scope_point at, bool reference,
                           const parameter_referents& referents = {}) -> bool {
    while (value != nullptr && value->kind == expression_kind::group &&
           value->children.size() == 1) {
        value = &value->children.front();
    }
    if (value == nullptr || value->kind != expression_kind::inspect) {
        return (!reference && returns_owned_call(tree, value, function, scopes, at, referents)) ||
            refers_into_function(returned_name(tree, value), function, scopes, at, reference,
                                 referents);
    }
    const auto& subject = value->children.front();
    return std::any_of(value->children.begin() + 2, value->children.end(),
                       [&](const expression& alternative) {
        if (alternative.kind != expression_kind::alternative) return false;
        const auto parts = inspect_alternative_of(tree.tokens, alternative);
        const auto name = returned_name(tree, parts.value);
        const auto binds = [&](const expression* bound) {
            return bound != nullptr && !name.empty() && tree.tokens[bound->first].text == name;
        };
        const auto bound = binds(parts.binding) ||
            (parts.destructuring != nullptr &&
             std::any_of(parts.destructuring->children.begin(),
                         parts.destructuring->children.end(),
                         [&](const expression& item) { return binds(&item); }));
        return returns_into_function(tree, bound ? &subject : parts.value, function, scopes, at,
                                     reference, referents);
    });
}

auto returns_into_function(const parsed_expression& text, const ir_declaration& function,
                           const scope_model& scopes, scope_point at, bool reference,
                           const parameter_referents& referents = {}) -> bool {
    return returns_into_function(text.tree(), whole_expression(text.tree()), function, scopes, at,
                                 reference, referents);
}

// Whether a returned `text` is a list, `()`, `(a, b)` or `(xs...)`, which
// initializes a temporary.
auto is_returned_list(const parsed_expression& text) -> bool {
    const auto& tree = text.tree();
    const auto* value = whole_expression(tree);
    return value != nullptr && is_list_group(tree.tokens, *value);
}

// The declaration of the reference local that a returned `text`, looked up
// at `at`, leads with, when its initializer is a call `f(args)` of what is
// not an object, as `r` in `r: cpp1_ref<const int> = make(); return r;`, so
// that it refers into the call's result; else null.
auto returned_call_binding(const parsed_expression& text, const scope_model& scopes,
                           scope_point at) -> const statement* {
    const auto name = returned_name(text);
    const auto* found = name.empty() ? nullptr : scopes.lookup(name, at);
    if (found == nullptr || found->kind != scope_model::entry_kind::object ||
        found->declared_parameter != nullptr || found->declaring_statement == nullptr ||
        found->is_static_or_alias) {
        return nullptr;
    }
    const auto& declaring = *found->declaring_statement;
    const auto* form = std::get_if<statement::declaration_form>(&declaring.form);
    if (form == nullptr || !form->declaration || form->is_let_else ||
        form->declaration->initializer.empty() ||
        !is_reference_type(form->declaration->type, scopes, scopes.at(declaring))) {
        return nullptr;
    }
    const auto& tree = form->declaration->initializer.tree();
    const auto* call = whole_expression(tree);
    while (call != nullptr && call->kind == expression_kind::group && call->children.size() == 1) {
        call = &call->children.front();
    }
    if (call == nullptr || call->kind != expression_kind::call ||
        call->children.front().kind != expression_kind::name) {
        return nullptr;
    }
    const auto* callee = scopes.lookup(tree.tokens[call->children.front().first].text,
                                       scopes.at(declaring));
    return callee != nullptr && callee->kind == scope_model::entry_kind::object ? nullptr
                                                                                : &declaring;
}

// The forwarding returns of `function` that refer into it: an error when the
// return type is a reference, `-> forward T` or `-> forward_ref _`, and
// otherwise, for `-> forward _`, a text whose type must not be a reference
// (a by-value `in` parameter then returns a value).
auto check_forward_returns(const statement_list& statements, const ir_declaration& function,
                           const scope_model& scopes, const parameter_referents& referents,
                           bool reference, initialization_plan& plan,
                           std::vector<diagnostic>& diagnostics) -> void {
    for (const auto& statement_ptr : statements) {
        const auto& statement = *statement_ptr;
        const auto* text = statement.kind == statement_kind::return_statement
            ? &statement.as<statement::expression_form>().text : nullptr;
        if (const auto* bound = text == nullptr ? nullptr
                : returned_call_binding(*text, scopes, scopes.at(statement))) {
            plan.reference_results.insert(statement_key(*bound, text_key::part::initializer));
        }
        if (text != nullptr && reference && is_returned_list(*text)) {
            diagnostics.push_back({"forward-return-reference", diagnostic_severity::error,
                statement.span, std::string{forward_temporary_message}});
        }
        else if (text != nullptr &&
                 returns_into_function(*text, function, scopes, scopes.at(statement),
                                       reference, referents)) {
            if (reference) {
                diagnostics.push_back({"forward-return-reference", diagnostic_severity::error,
                    statement.span, std::string{forward_return_message}});
            }
            else {
                plan.value_returns.insert(statement_key(statement));
            }
        }
        for_each_nested_list(statement, [&](const statement_list& nested) {
            check_forward_returns(nested, function, scopes, referents, reference, plan,
                                  diagnostics);
        });
    }
}

constexpr auto deduced_list_message = std::string_view{
    "a list '(...)' has no type to deduce the return type from - declare the return type, "
    "as '-> T'"};

// The returns of a list in `statements` of a function that deduces its return type.
auto check_deduced_list_returns(const statement_list& statements,
                                std::vector<diagnostic>& diagnostics) -> void {
    for (const auto& statement_ptr : statements) {
        const auto& statement = *statement_ptr;
        if (statement.kind == statement_kind::return_statement &&
            is_returned_list(statement.as<statement::expression_form>().text)) {
            diagnostics.push_back({"deduced-return-list", diagnostic_severity::error,
                statement.span, std::string{deduced_list_message}});
        }
        for_each_nested_list(statement, [&](const statement_list& nested) {
            check_deduced_list_returns(nested, diagnostics);
        });
    }
}

constexpr auto owned_address_message = std::string_view{
    "a return cannot return the address of a local variable or an 'in', 'copy', or 'move' "
    "parameter"};

// Whether a returned `text`, looked up at `at`, is the address `x&` of an
// object that `function` owns, which dangles once it returns.
auto returns_owned_address(const parsed_expression& text, const ir_declaration& function,
                           const scope_model& scopes, scope_point at,
                           const parameter_referents& referents = {}) -> bool {
    const auto* value = whole_expression(text.tree());
    return value != nullptr && value->kind == expression_kind::postfix &&
        text.tree().tokens[value->op].text == "&" &&
        refers_into_function(returned_name(text), function, scopes, at, true, referents);
}

// The returns in `statements` of `function`: one of the address of an object
// it owns, and a `return;` where a local or parameter hides one of its named
// return values, which the return names to return them.
auto check_returns(const statement_list& statements, const ir_declaration& function,
                   const scope_model& scopes, const parameter_referents& referents,
                   std::vector<diagnostic>& diagnostics) -> void {
    for (const auto& statement_ptr : statements) {
        const auto& statement = *statement_ptr;
        if (statement.kind == statement_kind::return_statement) {
            const auto point = scopes.at(statement);
            if (returns_owned_address(statement.as<statement::expression_form>().text, function,
                                      scopes, point, referents)) {
                diagnostics.push_back({"owned-address-return", diagnostic_severity::error,
                    statement.span, std::string{owned_address_message}});
            }
            for (const auto& named : function.named_returns) {
                const auto* found = scopes.lookup(named.value.name, point);
                const auto* declared = found != nullptr && found->declaring_statement != nullptr
                    ? std::get_if<statement::declaration_form>(&found->declaring_statement->form)
                    : nullptr;
                if (declared == nullptr || !declared->declaration ||
                    !declared->declaration->is_named_return) {
                    diagnostics.push_back({"hidden-named-return", diagnostic_severity::error,
                        statement.span, "'return;' returns named return value " +
                            named.value.name + ", which a local or parameter of the same "
                            "name hides here - rename that local or parameter"});
                }
            }
        }
        for_each_nested_list(statement, [&](const statement_list& nested) {
            check_returns(nested, function, scopes, referents, diagnostics);
        });
    }
}

auto is_star_run(std::string_view text) -> bool {
    return !text.empty() && text.find_first_not_of('*') == std::string_view::npos;
}

auto is_assignment_operator(std::string_view text) -> bool {
    return text == "=" || text == "+=" || text == "-=" || text == "*=" || text == "/=" ||
        text == "%=" || text == "<<=" || text == ">>=" || text == "&=" || text == "|=" ||
        text == "^=";
}

auto is_null_or_integer(const token& value) -> bool {
    return value.text == "nullptr" || value.kind == token_kind::integer_literal;
}

auto integer_signedness(const type_id& type) -> std::optional<bool>;

// cppfront's partial pointer-safety rules: a name is a pointer when it is
// declared with a `*` type, returns one, or is deduced from `x&`, `x*` or a
// pointer-valued name or call. Names are the program's resolved references.
class pointer_checker final {
public:
    pointer_checker(const ir_program& program, const scope_model& scopes,
                    const token_list& tokens)
        : program_{program}, scopes_{scopes}, all_tokens_{&tokens}, tokens_{&tokens} {
        for (auto index = std::size_t{0}; index < tokens.size(); ++index) {
            token_index_[key(tokens[index].span.begin)] = index;
        }
        ir_detail::visit_declarations(program.declarations, [&](const ir_declaration& value) {
            if (value.kind != declaration_kind::function || value.symbol == invalid_symbol ||
                !deduces_result_type(value)) {
                return;
            }
            const auto* returned = value.function_statements ? nullptr : &value.body;
            if (value.function_statements) {
                ir_detail::visit_statements(value.function_statements->statements,
                                            [&](const statement& item) {
                    const auto* form = std::get_if<statement::expression_form>(&item.form);
                    if (returned == nullptr && item.kind == statement_kind::return_statement &&
                        form != nullptr && !form->text.empty()) {
                        returned = &form->text;
                    }
                });
            }
            const auto position = returned != nullptr ? returned->position_of(0) : std::nullopt;
            const auto found = position ? token_index_.find(key(*position)) : token_index_.end();
            if (found != token_index_.end()) returned_.emplace(value.symbol, found->second);
        });
        for (const auto& reference : program.references) {
            references_.try_emplace(key(reference.span), reference.symbol);
        }
    }

    auto check() -> std::vector<diagnostic> {
        // A template parameter's default is checked with its declaration's.
        auto template_parameters = std::set<std::pair<std::uint32_t, std::uint32_t>>{};
        ir_detail::visit_declarations(program_.declarations, [&](const ir_declaration& value) {
            check_null_defaults(value.template_parameters);
            for (const auto& parameter : value.template_parameters) {
                template_parameters.insert(
                    {parameter.name_span.begin.line, parameter.name_span.begin.column});
            }
        });
        for (const auto& value : program_.symbols) {
            if (value.kind == declaration_kind::object && !value.name.empty() &&
                !template_parameters.contains({value.span.begin.line, value.span.begin.column})) {
                check_null_initializer(value);
            }
        }
        check_uses(*tokens_);
        for (const auto& expression : program_.function_expressions) {
            for (const auto& capture : expression.captures) {
                check_uses(parser_detail::source_tokens(capture.expression));
            }
        }
        return std::move(diagnostics_);
    }

private:
    // Checks the uses in `tokens`, and in the interpolations of its string literals.
    auto check_uses(const token_list& tokens) -> void {
        const auto* section = std::exchange(tokens_, &tokens);
        for (auto index = std::size_t{0}; index < tokens.size(); ++index) {
            check_use(index);
            check_typed_value(index);
            check_string_arithmetic(index);
            if (tokens_ == all_tokens_) check_written_pointer(index);
        }
        for (const auto& value : tokens) {
            if (value.kind != token_kind::string_literal) continue;
            for (const auto& part : parser_detail::interpolation_tokens(value)) check_uses(part);
        }
        tokens_ = section;
    }

    struct shape final {
        int stars = 0;
        // A deduced type: the initializer's leading name and how it is used.
        const symbol* source = nullptr;
        int dereferences = 0;
        int addresses = 0;
    };

    static auto key(const source_position& position) -> std::uint64_t {
        return (std::uint64_t{position.line} << 32) | position.column;
    }

    // A capture's first token begins where the name replacing the capture does.
    static auto key(const source_span& span) -> std::pair<std::uint64_t, std::uint64_t> {
        return {key(span.begin), key(span.end)};
    }

    auto text(std::size_t index) const -> std::string_view {
        return index < (*tokens_).size() ? std::string_view{(*tokens_)[index].text} : "";
    }

    // The name token `index` spells, without the `*` of `p*`.
    auto name_text(std::size_t index) const -> std::string_view {
        auto result = text(index);
        if ((*tokens_)[index].kind == token_kind::pointer_dereference) result.remove_suffix(1);
        return result;
    }

    // The number of tokens of a value of type std::nullptr_t, `std::nullptr_t()`
    // or `decltype(nullptr){}`, beginning at token `index`, or zero.
    auto null_object_length(std::size_t index) const -> std::size_t {
        auto at = index + (text(index) == "::" ? 1 : 0);
        if (text(at) == "std::nullptr_t") ++at;
        else if (text(at) == "decltype" && text(at + 1) == "(" && text(at + 2) == "nullptr" &&
                 text(at + 3) == ")") {
            at += 4;
        }
        else return 0;
        if ((text(at) == "(" && text(at + 1) == ")") || (text(at) == "{" && text(at + 1) == "}")) {
            return at + 2 - index;
        }
        return 0;
    }

    // Whether the value beginning at `index` is null or an integer: `nullptr`,
    // an integer literal or `()`, in any number of grouping parentheses.
    auto is_null_value(std::size_t index) const -> bool {
        auto depth = std::size_t{0};
        while (text(index + depth) == "(") ++depth;
        if (depth > 0 && text(index + depth) == ")") return true;
        if (index + depth >= (*tokens_).size()) return false;
        auto length = null_object_length(index + depth);
        if (length == 0) {
            if (!is_null_or_integer((*tokens_)[index + depth])) return false;
            length = 1;
        }
        for (auto close = std::size_t{0}; close < depth; ++close) {
            if (text(index + depth + length + close) != ")") return false;
        }
        return true;
    }

    auto name_token(const symbol& value) const -> std::optional<std::size_t> {
        const auto found = token_index_.find(key(value.span.begin));
        if (found == token_index_.end()) return std::nullopt;
        for (auto index = found->second; index < (*all_tokens_).size() && index < found->second + 4;
             ++index) {
            if ((*all_tokens_)[index].text == value.name) return index;
        }
        return std::nullopt;
    }

    // The object, parameter or function without overloads token `index` names.
    auto referenced(std::size_t index) const -> const symbol* {
        const auto found = references_.find(key((*tokens_)[index].span));
        if (found == references_.end()) return nullptr;
        const auto* value = find_symbol(program_, found->second);
        if (value == nullptr || (value->kind != declaration_kind::object &&
                                 value->kind != declaration_kind::function)) {
            return nullptr;
        }
        // A call of an overloaded function may take any of its overloads, and
        // a Cpp1 line that holds a namespace function's name may declare one.
        const auto outside = scopes_.outside(value->id);
        if (value->kind == declaration_kind::function &&
            (scopes_.declared(outside.scope, value->name).size() > 1 ||
             (scopes_.enclosing_type(outside) == nullptr &&
              program_.cpp1_words.contains(value->name)))) {
            return nullptr;
        }
        // An unqualified name may name a member of a base of Cpp1 code
        // instead, and a using-directive of Cpp1 code's names may add an overload.
        const auto qualified = index > 0 && (text(index - 1) == "::" || text(index - 1) == ".");
        const auto at = scopes_.at((*tokens_)[index].span.begin);
        if (!qualified && (scopes_.in_unseen_base(name_text(index), at) ||
                           (value->kind == declaration_kind::function &&
                            scopes_.nominates_unseen(name_text(index), at)))) {
            return nullptr;
        }
        return value;
    }

    // The data member or function `index` names in `object.member`, when
    // `object` is declared with a type declared here, possibly const,
    // qualified, an alias or a template's specialization, which has that
    // member and, for a function, no overload of it.
    auto member_referenced(std::size_t index) const -> const symbol* {
        const auto& object_token = (*tokens_)[index - 2];
        // A member of a captured `this$` is the one the resolver finds.
        if (is_capture_name(object_token.text)) {
            if (const auto* member = referenced(index)) return member;
        }
        const auto* object = referenced(index - 2);
        if (object == nullptr || object->kind != declaration_kind::object) return nullptr;
        const auto type = written_type(*object);
        const auto* core = &type;
        // A dereference `p*.m` names a member of the pointee.
        auto dereferences = object_token.kind == token_kind::pointer_dereference ? 1 : 0;
        while ((core->kind == type_kind::constant ||
                (dereferences != 0 && core->kind == type_kind::pointer)) &&
               !core->children.empty()) {
            if (core->kind == type_kind::pointer) --dereferences;
            core = &core->children.front();
        }
        if (dereferences != 0 || core->kind != type_kind::name || core->components.empty()) {
            return nullptr;
        }
        auto name = std::string{core->is_global ? "::" : ""};
        for (auto part = std::size_t{0}; part < core->components.size(); ++part) {
            if (part != 0) name += "::";
            name += core->components[part].identifier;
        }
        const auto* owner = scopes_.lookup(name, scopes_.at(object->span.begin));
        if (owner != nullptr) owner = scopes_.resolve(*owner);
        if (owner == nullptr || owner->kind != scope_model::entry_kind::type) return nullptr;
        if (scopes_.cpp1_specialized(*owner, *core, program_.cpp1_words)) return nullptr;
        const auto* member = scopes_.member(*owner, name_text(index));
        using kind = scope_model::entry_kind;
        if (member == nullptr || (member->kind != kind::object &&
                                  (member->kind != kind::function ||
                                   scopes_.overloads(*member).size() != 1))) {
            return nullptr;
        }
        return find_symbol(program_, member->symbol);
    }

    // Whether `name` is a capture's `_N`, which replaces it in a function expression.
    static auto is_capture_name(std::string_view name) -> bool {
        return name.size() >= 2 && name.front() == '_' &&
            name.find_first_not_of("0123456789", 1) == std::string_view::npos;
    }

    auto all_text(std::size_t index) const -> std::string_view {
        return index < (*all_tokens_).size() ? std::string_view{(*all_tokens_)[index].text} : "";
    }

    // How many parentheses open at `start` and close at `end` in order, 2 in
    // `((v))`: the one at `start + i` closes at `end - i` when the depth after
    // each token from the first one that is not `(` stays above `i` before there.
    auto grouping_depth(std::size_t start, std::size_t end) const -> std::size_t {
        auto leading = std::size_t{1};
        while (start + leading < end && all_text(start + leading) == "(") ++leading;
        auto lowest = std::vector<std::size_t>{};
        auto depth = leading;
        for (auto index = start + leading; index < end; ++index) {
            if (all_text(index) == "(") ++depth;
            if (all_text(index) == ")") --depth;
            lowest.push_back(lowest.empty() ? depth : std::min(lowest.back(), depth));
        }
        auto result = std::size_t{1};
        while (result < leading && (end - result <= start + leading ||
                                    lowest[end - result - 1 - (start + leading)] > result)) {
            ++result;
        }
        return result;
    }

    // The first token of the value that deduces the type of `value`: the
    // initializer of an object of deduced type, `x := v` or `x: const _ = v`,
    // or the first returned value of a function whose result type is deduced.
    auto deduced_initializer(const symbol& value) const -> std::optional<std::size_t> {
        if (value.kind == declaration_kind::function) {
            const auto found = returned_.find(value.id);
            return found == returned_.end() ? std::nullopt : std::optional{found->second};
        }
        const auto name = name_token(value);
        if (!name) return std::nullopt;
        auto index = *name + 1;
        if (all_text(index) == ":=") return index + 1;
        if (all_text(index) != ":") return std::nullopt;
        for (auto depth = 0; all_text(index) != "=" || depth != 0; ++index) {
            const auto token = all_text(index);
            if (token == "(" || token == "[" || token == "<") ++depth;
            else if (token == ")" || token == "]" || token == ">") --depth;
            else if (token == ">>") depth -= 2;
            if (depth < 0 || token.empty() ||
                (depth == 0 && (token == "," || token == ";" || token == "{"))) {
                return std::nullopt;
            }
        }
        return index + 1;
    }

    // The tokens [first, last) of the section, spelled as a type.
    auto spelled_type(std::size_t first, std::size_t last) const -> type_id {
        auto spelled = std::string{};
        for (auto index = first; index < last; ++index) {
            spelled += all_text(index);
            spelled += ' ';
        }
        return parse_type(spelled);
    }

    // The end of the operand or type beginning at `index`: the first token
    // outside brackets and template argument lists that `part` does not hold.
    template <class Part>
    auto operand_end(std::size_t index, const Part& part) const -> std::size_t {
        const auto& tokens = *all_tokens_;
        while (index < tokens.size()) {
            const auto token = all_text(index);
            if (token == "(" || token == "[") {
                index = detail::bracket_end(tokens, index, tokens.size()) + 1;
            }
            else if (token == "<" && index > 0 && tokens[index - 1].kind == token_kind::identifier) {
                const auto close = detail::angle_close(tokens, index, tokens.size());
                if (!close) return index;
                index = *close + 1;
            }
            else if (part(tokens[index])) {
                ++index;
            }
            else {
                return index;
            }
        }
        return index;
    }

    // The type of the value beginning at token `start` of the section when
    // it is written there: `T` in the typed value `:T = v`, in
    // `unchecked_cast<T>(v)`, in `v as T` for a postfix expression `v`, and
    // in `inspect v -> T { ... }`.
    auto initializer_type(std::size_t start) const -> std::optional<type_id> {
        const auto& tokens = *all_tokens_;
        const auto ends = [&](std::size_t index) {
            const auto token = all_text(index);
            return index >= tokens.size() || token == ";" || token == "," || token == ")";
        };
        const auto type_part = [](const token& value) {
            return (value.kind == token_kind::identifier && value.text != "as" &&
                    value.text != "is") ||
                value.text == "::" || value.text == "->" || is_star_run(value.text);
        };
        // Grouping parentheses around the whole value, `((p as *int))`.
        if (all_text(start) == "(") {
            const auto end = detail::bracket_end(tokens, start, tokens.size());
            if (ends(end + 1)) return initializer_type(start + grouping_depth(start, end));
        }
        if (all_text(start) == ":") {
            auto depth = 0;
            for (auto index = start + 1; index < tokens.size(); ++index) {
                const auto token = all_text(index);
                if (depth == 0 && (token == "=" || token == "==")) {
                    return spelled_type(start + 1, index);
                }
                if (depth == 0 && (token == ";" || token == ")")) break;
                if (token == "(" || token == "[") ++depth;
                if (token == ")" || token == "]") --depth;
            }
            return std::nullopt;
        }
        if (all_text(start) == "unchecked_cast" && all_text(start + 1) == "<") {
            const auto close = detail::angle_close(tokens, start + 1, tokens.size());
            if (!close || all_text(*close) != ">" || all_text(*close + 1) != "(" ||
                !ends(detail::bracket_end(tokens, *close + 1, tokens.size()) + 1)) {
                return std::nullopt;
            }
            return spelled_type(start + 2, *close);
        }
        if (all_text(start) == "inspect") {
            const auto arrow = operand_end(start + 1, [](const token& value) {
                return value.text != "->" && value.text != "{" && value.text != ";";
            });
            const auto brace = operand_end(arrow + 1, type_part);
            if (all_text(arrow) != "->" || all_text(brace) != "{" ||
                !ends(detail::bracket_end(tokens, brace, tokens.size()) + 1)) {
                return std::nullopt;
            }
            return spelled_type(arrow + 1, brace);
        }
        const auto as = operand_end(start, [](const token& value) {
            return (value.kind == token_kind::identifier && value.text != "as" &&
                    value.text != "is") ||
                value.kind == token_kind::pointer_dereference || value.text == "this" ||
                value.text == "::" || value.text == "." || value.text == ".." ||
                value.text == "$" || value.text == "&" || is_star_run(value.text);
        });
        if (as == start || all_text(as) != "as") return std::nullopt;
        const auto end = operand_end(as + 1, type_part);
        if (end == as + 1 || !ends(end)) return std::nullopt;
        return spelled_type(as + 1, end);
    }

    // The type of `value`: its declared type, or that of the value that
    // deduces it when that is written, `T` in `x := :T = v;`.
    auto written_type(const symbol& value) const -> type_id {
        if (value.type.empty() || value.type.is_cpp1_auto() || is_deduced(value.type)) {
            const auto start = deduced_initializer(value);
            if (auto written = start ? initializer_type(*start) : std::nullopt) return *written;
        }
        return value.type;
    }

    // `written_type(value)` through the type aliases declared here.
    auto value_type(const symbol& value) const -> type_id {
        return unaliased(written_type(value), scopes_, scopes_.at(value.span.begin));
    }

    // Whether `type` is deduced, possibly const: `_`, `const _` or `_ is C`.
    static auto is_deduced(const type_id& type) -> bool {
        const auto* core = &type;
        while (core->kind == type_kind::constant && !core->children.empty()) {
            core = &core->children.front();
        }
        return core->is_wildcard();
    }

    auto shape_of(const symbol& value) const -> shape {
        auto result = shape{};
        if (const auto type = value_type(value); !is_deduced(type)) {
            result.stars = pointer_depth(type);
            return result;
        }
        const auto start = deduced_initializer(value);
        if (!start) return result;
        auto index = *start;
        // Grouping parentheses around the whole initializer, `(p)`.
        auto groups = std::size_t{0};
        for (; text(index) == "("; ++index) ++groups;
        // A qualified name is its last name, `N::p`.
        if (text(index) == "::") ++index;
        while (index + 2 < (*tokens_).size() && text(index + 1) == "::" &&
               (*tokens_)[index].kind == token_kind::identifier) {
            index += 2;
        }
        if (index >= (*tokens_).size()) return result;
        // The initializer is a postfix expression on a name or `this`. Its
        // pointer depth follows the last name in it, `p`, `s.p` or `this.p`,
        // and the calls of a first name, dereferences and addresses after it;
        // one that ends in `&`, as `v[0]&`, is a pointer.
        const auto& first = (*tokens_)[index];
        const auto is_this = first.kind == token_kind::keyword && first.text == "this";
        if (first.kind != token_kind::pointer_dereference &&
            first.kind != token_kind::identifier && !is_this) {
            return result;
        }
        auto base = index;
        auto next = index + 1;
        if (text(next) == "$") ++next;
        if (first.kind == token_kind::pointer_dereference) result.dereferences = 1;
        auto called = false;
        auto unknown = false;
        auto address_last = false;
        for (;;) {
            const auto token = text(next);
            if (token != "." && token != "(" && token != "[" && token != "&" &&
                !is_star_run(token)) {
                break;
            }
            address_last = token == "&";
            if (token == "." && next + 1 < (*tokens_).size() &&
                ((*tokens_)[next + 1].kind == token_kind::identifier ||
                 (*tokens_)[next + 1].kind == token_kind::pointer_dereference)) {
                base = next + 1;
                next += 2;
                result.dereferences =
                    (*tokens_)[base].kind == token_kind::pointer_dereference ? 1 : 0;
                result.addresses = 0;
                called = unknown = false;
            }
            else if (token == "(" || token == "[") {
                const auto call_of_name = token == "(" && base == index && !is_this && !called &&
                    !unknown && result.dereferences == 0 && result.addresses == 0 &&
                    first.kind == token_kind::identifier;
                called = called || call_of_name;
                unknown = unknown || !call_of_name;
                next = detail::bracket_end(*tokens_, next, (*tokens_).size()) + 1;
            }
            else if (is_star_run(token)) {
                result.dereferences += static_cast<int>(token.size());
                ++next;
            }
            else if (token == "&") {
                ++result.addresses;
                ++next;
            }
            else {
                break;
            }
        }
        for (; groups > 0; --groups, ++next) {
            if (text(next) != ")") return shape{};
        }
        if (next < (*tokens_).size() && text(next) != ";" && text(next) != ")" &&
            text(next) != ",") {
            return shape{};
        }
        const auto* source = unknown ? nullptr
            : base == index ? referenced(index)
            : text(base - 2) == "this" ? referenced(base) : member_referenced(base);
        if (source == nullptr) return address_last ? shape{.stars = 1} : shape{};
        if (called && source->kind != declaration_kind::function) {
            result.stars = std::max(
                0, call_pointer_depth(*source) + result.addresses - result.dereferences);
            return result;
        }
        result.source = source;
        return result;
    }

    // The pointer depth of what calling `value`, a pointer to a function, returns.
    auto call_pointer_depth(const symbol& value) const -> int {
        const auto point = scopes_.at(value.span.begin);
        const auto unaliased_type = unaliased(value.type, scopes_, point);
        const auto& type = unaliased_type.core();
        return type.is_function() && !type.children.empty()
            ? pointer_depth(unaliased(type.children.back(), scopes_, point)) : 0;
    }

    auto is_pointer(const symbol* value, int dereferences, int addresses, int depth = 0)
        -> bool {
        if (addresses > dereferences) return true;
        if (value == nullptr || depth > 16) return false;
        auto found = shapes_.find(value);
        if (found == shapes_.end()) {
            // A declaration's tokens are the section's, not an interpolation's or a capture's.
            const auto* section = std::exchange(tokens_, all_tokens_);
            found = shapes_.emplace(value, shape_of(*value)).first;
            tokens_ = section;
        }
        const auto& value_shape = found->second;
        if (value_shape.source != nullptr) {
            const auto* source = value_shape.source;
            return is_pointer(source, dereferences + value_shape.dereferences,
                              addresses + value_shape.addresses, depth + 1);
        }
        return value_shape.stars + addresses - dereferences > 0;
    }

    // Whether token `index` is a whole operand naming an object of class type,
    // whose `+` or `-` with a pointer is an operator call, as for `std::string`.
    auto is_class_object(std::size_t index) const -> bool {
        if (index >= (*tokens_).size() || (*tokens_)[index].kind != token_kind::identifier) return false;
        if (index > 0 && (text(index - 1) == "." || text(index - 1) == ".." ||
                          text(index - 1) == "::")) {
            return false;
        }
        const auto next = text(index + 1);
        if (next == "." || next == ".." || next == "(" || next == "[" || next == "::" ||
            next == "$" || next == "&" || next == "<") {
            return false;
        }
        const auto* value = referenced(index);
        if (value == nullptr || value->kind != declaration_kind::object) return false;
        const auto type = value_type(*value);
        return pointer_depth(type) == 0 && type.core().kind == type_kind::name &&
            !integer_signedness(type);
    }

    // Whether `value` has a deduced type that is not visibly an integer: a
    // generic parameter, or a local not initialized with an integer literal.
    auto is_deduced_non_integer(const symbol& value) const -> bool {
        const auto type = value_type(value);
        if (!type.empty() && !type.is_cpp1_auto() && !is_deduced(type)) return false;
        const auto start = deduced_initializer(value);
        if (!start) return true;
        const auto& tokens = *all_tokens_;
        const auto index = *start;
        return index + 1 >= tokens.size() || tokens[index].kind != token_kind::integer_literal ||
            tokens[index + 1].text != ";";
    }

    auto add(std::size_t index, std::string code, std::string message) -> void {
        diagnostics_.push_back({std::move(code), diagnostic_severity::error,
                                (*tokens_)[index].span, std::move(message)});
    }

    auto check_null_initializer(const symbol& value) -> void {
        const auto name = name_token(value);
        if (!name || text(*name + 1) != ":" ||
            pointer_depth(unaliased(value.type, scopes_, scopes_.at(value.span.begin))) == 0) {
            return;
        }
        check_null_initializer(*name + 2);
    }

    // Each pointer value template parameter's default.
    auto check_null_defaults(const std::vector<template_parameter>& parameters) -> void {
        for (const auto& parameter : parameters) {
            if (parameter.default_value.empty() ||
                pointer_depth(unaliased(parameter.type, scopes_,
                                        scopes_.at(parameter.type.span.begin))) == 0) {
                continue;
            }
            if (const auto found = token_index_.find(key(parameter.type.span.begin));
                found != token_index_.end()) {
                check_null_initializer(found->second);
            }
        }
    }

    // The initializer after the type beginning at token `index`.
    auto check_null_initializer(std::size_t index) -> void {
        for (auto depth = 0; index < (*tokens_).size(); ++index) {
            if (text(index) == "(" || text(index) == "[" || text(index) == "{") ++depth;
            else if (text(index) == ")" || text(index) == "]" || text(index) == "}") {
                if (--depth < 0) return;
            }
            else if (depth == 0 && (text(index) == ";" || text(index) == ",")) return;
            else if (depth == 0 && (text(index) == "=" || text(index) == "==")) break;
        }
        ++index;
        if (index >= (*tokens_).size()) return;
        if (is_null_value(index)) {
            add(index, "pointer-null-initialization",
                "pointer cannot be initialized to null or int - leave it uninitialized and "
                "then set it to a non-null value when you have one");
        }
    }

    // A typed value of a pointer type, an unnamed object, `:*int = value`,
    // whose `:` is token `index`; a named declaration's `:` follows its name.
    auto check_typed_value(std::size_t index) -> void {
        if (index == 0 || text(index) != ":") return;
        const auto previous = text(index - 1);
        if ((*tokens_)[index - 1].kind == token_kind::identifier || previous == ")" ||
            previous == "]" || previous == ">" || previous == "...") {
            return;
        }
        auto spelled = std::string{};
        for (auto next = index + 1; next < (*tokens_).size() && text(next) != "=" &&
                                    text(next) != ";" && text(next) != "{";
             ++next) {
            spelled += text(next);
            spelled += ' ';
        }
        const auto point = scopes_.at((*tokens_)[index].span.begin);
        if (pointer_depth(unaliased(parse_type(spelled), scopes_, point)) == 0) return;
        check_null_initializer(index + 1);
    }

    // Whether the `*` that ends token `index` is postfix: it is binary when an
    // operand follows, and `p*()` calls `p*`.
    auto postfix_star(std::size_t index) const -> bool {
        const auto next = index + 1;
        if (text(next) == "(") return text(next + 1) == ")";
        if (next >= (*tokens_).size()) return true;
        const auto kind = (*tokens_)[next].kind;
        if (kind == token_kind::punctuation || kind == token_kind::pointer_suffix) {
            return text(next) != "::" && text(next) != "!" && text(next) != ":";
        }
        return kind == token_kind::end_of_file ||
            (detail::is_statement_word(text(next)) && !(*tokens_)[next].escaped_identifier);
    }

    // Whether the `(` at `index` groups rather than calls or begins a list.
    auto grouping(std::size_t index) const -> bool {
        if (index == 0) return true;
        const auto& previous = (*tokens_)[index - 1];
        if (previous.kind == token_kind::identifier) {
            return detail::is_statement_word(previous.text) && !previous.escaped_identifier;
        }
        return previous.text != ")" && previous.text != "]" && previous.text != ">" &&
            previous.text != "$" && previous.text != "...";
    }

    // Whether the operand beginning at token `start` is the right operand of a
    // binary `+` after an integer literal or a name that is neither a pointer,
    // of class type nor of a deduced type other than an integer literal's.
    auto adds_to(std::size_t start) -> bool {
        const auto left = start - 2;
        if (start < 2 || text(start - 1) != "+" ||
            !((*tokens_)[left].kind == token_kind::integer_literal ||
              ((*tokens_)[left].kind == token_kind::identifier && text(left - 1) != "." &&
               text(left - 1) != ".."))) {
            return false;
        }
        const auto* named = (*tokens_)[left].kind == token_kind::identifier
            ? referenced(left) : nullptr;
        return (named == nullptr || (!is_pointer(named, 0, 0) &&
                                     !is_deduced_non_integer(*named))) &&
            !is_class_object(left);
    }

    auto check_use(std::size_t index) -> void {
        const auto& value = (*tokens_)[index];
        const auto star = value.kind == token_kind::pointer_dereference;
        if (value.kind != token_kind::identifier && !star) return;
        // A member named through `this.` is checked like the bare name, and
        // one named through an object like the member of its type.
        const auto through_this =
            index > 1 && text(index - 1) == "." && text(index - 2) == "this";
        const auto through_object = index > 1 && text(index - 1) == "." && !through_this;
        if (index > 0 && !through_this && !through_object &&
            (text(index - 1) == "." || text(index - 1) == ".." || text(index - 1) == "->")) {
            return;
        }
        if (text(index + 1) == ":" || text(index + 1) == ":=") return;
        // `p*` is one token, whose `*` may still be binary, as in `p*(2)`.
        if (star && !postfix_star(index)) return;
        const auto* found = through_object ? member_referenced(index) : referenced(index);
        // The operand is the name, its postfix dereferences `pp**`, and any
        // grouping parentheses around them, `(p)`.
        auto start = through_this || through_object ? index - 2 : index;
        while (start > 1 && text(start - 1) == "::") start -= 2;
        auto last = index;
        auto dereferences = star ? 1 : 0;
        if (star || text(index + 1) != "(") {
            for (; is_star_run(text(last + 1)) && postfix_star(last + 1); ++last) {
                dereferences += static_cast<int>(text(last + 1).size());
            }
        }
        if (found == nullptr || !is_pointer(found, dereferences, 0)) return;
        auto grouped = false;
        while (start > 0 && text(start - 1) == "(" && text(last + 1) == ")" &&
               grouping(start - 1)) {
            --start;
            ++last;
            grouped = true;
        }
        // The whole right operand of a binary `+`, after an integer literal or a
        // name that is neither a pointer, of class type nor of a deduced type
        // other than an integer literal's, as in `1 + p`.
        const auto next = text(last + 1);
        const auto whole = next != "." && next != ".." && next != "(" && next != "[" &&
            next != "->" && next != "*" && next != "&" && next != "$" && next != "::" &&
            next != "++" && next != "--";
        if (whole && adds_to(start)) {
            add(start - 1, "pointer-arithmetic",
                "+ - pointer arithmetic is illegal - use std::span or gsl::span instead");
        }
        auto op = last + 1;
        const auto called = !grouped && dereferences == 0 && text(op) == "(";
        if (called) op = detail::bracket_end(*tokens_, op, (*tokens_).size()) + 1;
        const auto operation = text(op);
        if (called && found->kind != declaration_kind::function &&
            call_pointer_depth(*found) == 0) {
            return;
        }
        if (operation == "++" || operation == "--" || operation == "[") {
            add(op, "pointer-arithmetic", std::string{operation} +
                " - pointer arithmetic is illegal - use std::span or gsl::span instead");
        }
        else if (operation == "~") {
            add(op, "pointer-bitwise", std::string{operation} +
                " - pointer bitwise manipulation is illegal - use std::bit_cast to convert to "
                "raw bytes first");
        }
        else if (!called && is_assignment_operator(operation) && is_null_value(op + 1)) {
            add(op, "pointer-null-assignment", std::string{operation} +
                " - pointer assignment from null or integer is illegal");
        }
        else if ((operation == "+" || operation == "+=" || operation == "-" || operation == "-=") &&
                 !is_class_object(op + 1)) {
            add(op, "pointer-arithmetic", std::string{operation} +
                " - pointer arithmetic is illegal - use std::span or gsl::span instead");
        }
    }

    // Arithmetic on a value whose pointer type is written, as for a name
    // deduced from it: `(:*T = v)`, `(v as *T)` or `(inspect v -> *T { ... })`
    // in grouping parentheses at token `index`, `unchecked_cast<*T>(v)`, or
    // `v as *T` whose `as` is token `index`, followed by `+`, `-` or `[`.
    auto check_written_pointer(std::size_t index) -> void {
        auto type = std::optional<type_id>{};
        auto last = index;
        if (text(index) == "(" && grouping(index)) {
            type = initializer_type(index + 1);
            last = detail::bracket_end(*tokens_, index, (*tokens_).size());
        }
        else if (text(index) == "unchecked_cast" && text(index + 1) == "<") {
            const auto close = detail::angle_close(*tokens_, index + 1, (*tokens_).size());
            if (close && text(*close) == ">" && text(*close + 1) == "(") {
                type = spelled_type(index + 2, *close);
                last = detail::bracket_end(*tokens_, *close + 1, (*tokens_).size());
            }
        }
        else if (text(index) == "as") {
            last = operand_end(index + 1, [](const token& value) {
                return value.kind == token_kind::identifier || value.text == "::" ||
                    is_star_run(value.text);
            });
            if (last > index + 1) type = spelled_type(index + 1, last);
            --last;
        }
        if (!type ||
            pointer_depth(unaliased(*type, scopes_, scopes_.at((*tokens_)[index].span.begin))) == 0) {
            return;
        }
        const auto op = text(last + 1);
        if ((op == "+" || op == "-" || op == "[") && !is_class_object(last + 2)) {
            add(last + 1, "pointer-arithmetic", std::string{op} +
                " - pointer arithmetic is illegal - use std::span or gsl::span instead");
        }
        else if (text(index) != "as" && op != "." && op != ".." && op != "*" && adds_to(index)) {
            add(index - 1, "pointer-arithmetic",
                "+ - pointer arithmetic is illegal - use std::span or gsl::span instead");
        }
    }

    // Whether token `index` is a whole operand that is visibly an integer, a
    // character or a bool: such a literal without a user-defined suffix, or a
    // name declared with such a type or deduced from such a literal.
    auto is_integral_operand(std::size_t index) const -> bool {
        if (index >= (*tokens_).size()) return false;
        const auto& value = (*tokens_)[index];
        const auto next = text(index + 1);
        if (next == "." || next == ".." || next == "(" || next == "[" || next == "::" ||
            next == "$" || next == "++" || next == "--" || next == "->" || next == "<" ||
            next == "as" || next == "is" ||
            (index > 0 && (text(index - 1) == "." || text(index - 1) == ".." ||
                           text(index - 1) == "::"))) {
            return false;
        }
        const auto plain_literal = [](const token& literal) {
            if (literal.kind == token_kind::character_literal) return literal.text.ends_with('\'');
            return literal.kind == token_kind::integer_literal &&
                literal.text.find_first_not_of("0123456789abcdefABCDEFxXuUlLzZ'") ==
                    std::string::npos;
        };
        if (plain_literal(value) || value.text == "true" || value.text == "false") return true;
        if (value.kind != token_kind::identifier) return false;
        const auto* found = referenced(index);
        if (found == nullptr || found->kind != declaration_kind::object) return false;
        const auto type = value_type(*found);
        if (!type.empty() && !type.is_cpp1_auto() && !is_deduced(type)) {
            if (integer_signedness(type)) return true;
            const auto* core = &type;
            while (core->kind == type_kind::constant && !core->children.empty()) {
                core = &core->children.front();
            }
            static constexpr auto others = std::array<std::string_view, 6>{
                "char", "bool", "wchar_t", "char8_t", "char16_t", "char32_t"};
            return std::ranges::find(others, core->text) != others.end();
        }
        const auto start = deduced_initializer(*found);
        const auto& tokens = *all_tokens_;
        return start && *start + 1 < tokens.size() && plain_literal(tokens[*start]) &&
            tokens[*start + 1].text == ";";
    }

    // Whether token `index` is an ordinary or prefixed string literal without
    // an interpolation or a suffix, which is an array.
    auto is_array_literal(std::size_t index) const -> bool {
        if (index >= (*tokens_).size() || (*tokens_)[index].kind != token_kind::string_literal) {
            return false;
        }
        const auto& literal = (*tokens_)[index].text;
        return !literal.starts_with('$') && detail::scan_interpolations(literal).parts.empty() &&
            !(index + 1 < (*tokens_).size() &&
              parser_detail::is_literal_suffix((*tokens_)[index], (*tokens_)[index + 1]));
    }

    // `"abc" + 1`, `1 + "abc"` and `"abc" - 1`, whose whole operands are a
    // string literal, which decays to a pointer, and a visibly integral value.
    auto check_string_arithmetic(std::size_t index) -> void {
        const auto op = text(index);
        if (index == 0 || (op != "+" && op != "-")) return;
        const auto binds = [](std::string_view word) {
            return word == "+" || word == "-" || word == "*" || word == "/" || word == "%";
        };
        const auto message = std::string{op} +
            " - a string literal is an array, so this is pointer arithmetic, which is illegal - "
            "use std::string or std::string_view to concatenate or take a substring";
        // A run of adjacent string literals ends before the operator.
        if ((*tokens_)[index - 1].kind == token_kind::string_literal) {
            auto first = index - 1;
            while (first > 0 && (*tokens_)[first - 1].kind == token_kind::string_literal) --first;
            for (auto at = first; at < index; ++at) {
                if (!is_array_literal(at)) return;
            }
            if ((first == 0 || !binds(text(first - 1))) && is_integral_operand(index + 1) &&
                !binds(text(index + 2))) {
                add(index, "pointer-arithmetic", message);
            }
            return;
        }
        // Or begins after it.
        if (op != "+" || !is_integral_operand(index - 1) ||
            (index > 1 && binds(text(index - 2)))) {
            return;
        }
        auto last = index + 1;
        for (; last < (*tokens_).size() && (*tokens_)[last].kind == token_kind::string_literal;
             ++last) {
            if (!is_array_literal(last)) return;
        }
        const auto next = text(last);
        if (last == index + 1 || next == "[" || next == "." || next == ".." || binds(next)) return;
        add(index, "pointer-arithmetic", message);
    }

    const ir_program& program_;
    const scope_model& scopes_;
    const token_list* all_tokens_;
    const token_list* tokens_;
    std::unordered_map<std::uint64_t, std::size_t> token_index_;
    std::map<std::pair<std::uint64_t, std::uint64_t>, symbol_id> references_;
    std::unordered_map<const symbol*, shape> shapes_;
    // The first token of the first value each function of deduced result type returns.
    std::unordered_map<symbol_id, std::size_t> returned_;
    std::vector<diagnostic> diagnostics_;
};


// A mention of a name in an expression text.
struct use_site final {
    // The text holding the mention: a capture has its own text.
    text_key text;
    std::vector<std::size_t> path;
    std::string name;
    // The declaration the mention names.
    const scope_entry* target = nullptr;
    // Inside a fold or the operand of a pack expansion `x...`, where the
    // mention may be evaluated more than once, so it is never moved from
    // unless it names the pack expanded.
    bool expanded = false;
    // The function name of a UFCS call `x.f()`, which names no member of `this`.
    bool function_name = false;
    // In a compile-time context, where a mention is not a use.
    bool compile_time = false;
    // A use that is not moved: with experiment `move-only-to-known-callees`,
    // a call argument not known to be taken by value or rvalue reference; a
    // pattern test's subject, or a mention of a name its bindings refer to;
    // a pack indexed, `xs...[i]`, whose other elements remain; a mention in
    // the operand of a postfix `&`, `++` or `--`.
    bool unmoved_argument = false;
    // The inspect alternatives whose value holds the mention; see `mention`.
    std::vector<std::pair<const expression*, const expression*>> alternatives;
    // A whole argument every candidate callee takes `inout`: where.
    std::optional<source_span> inout_argument;
    // The innermost inspect expression whose subject holds the mention.
    const expression* subject_of = nullptr;
    // The inspects of `alternatives` whose alternative holding the mention
    // binds no names, so that their subject is evaluated before the mention
    // and not read after it.
    std::vector<const expression*> after_subject;
};

// Whether at most one of two mentions is evaluated: they are in the values of
// different alternatives of one inspect.
auto exclusive(const use_site& a, const use_site& b) -> bool {
    return std::ranges::any_of(a.alternatives, [&](const auto& first) {
        return std::ranges::any_of(b.alternatives, [&](const auto& second) {
            return first.first == second.first && first.second != second.second;
        });
    });
}

// Whether `node` holds a for-comprehension (experiment `comprehension`).
auto holds_comprehension(const expression& node) -> bool {
    return node.kind == expression_kind::comprehension ||
        std::ranges::any_of(node.children, [](const expression& child) {
            return holds_comprehension(child);
        });
}

// The text lowering renders for a single-expression body: `_ = value` discards `value`.
auto expression_body_text(const parsed_expression& body) -> parsed_expression {
    const auto& tokens = body.tree().tokens;
    if (tokens.size() > 2 && tokens[0].text == "_" && tokens[1].text == "=") {
        return parsed_expression{body.source().substr(body.source().find('=') + 1)};
    }
    return body;
}

// Whether `entry` is a member of `owner` or of its bases whose mention uses an
// object of it: not a nested type, an `==` member, a function none of whose
// overloads has `this` or a template parameter.
auto object_member(const scope_model& scopes, const scope_entry& entry, const scope_entry& owner)
    -> bool {
    using enum scope_model::entry_kind;
    return entry.kind != template_parameter && entry.kind != type &&
        entry.kind != concept_declaration && !(entry.kind == object && entry.is_static_or_alias) &&
        !(entry.kind == function && !scopes.overload_has_this(entry)) &&
        (scopes.declared_in(entry, owner) || scopes.member(owner, entry.name) == &entry ||
         std::ranges::any_of(owner.bases, [&](const type_id& base) {
             return scopes.base_member(base, entry.name, {owner.scope, owner.ordinal}) == &entry;
         }));
}

// What an unqualified `name` at `point` names: as lookup finds it, but a data
// member or function of a base of the enclosing type, a template base
// included, where no lookup finds the name or finds it outside the type.
auto named_at(const scope_model& scopes, std::string_view name, scope_point point)
    -> const scope_entry* {
    const auto* found = scopes.lookup(name, point);
    const auto* type = scopes.enclosing_type(point);
    if (type == nullptr || type->bases.empty() ||
        (found != nullptr && found != scopes.lookup(name, {type->scope, type->ordinal}))) {
        return found;
    }
    for (const auto& base : type->bases) {
        if (const auto* member = scopes.base_member(base, name, {type->scope, type->ordinal})) {
            return member;
        }
    }
    return found;
}

// The name a returned expression consists of, which Cpp1 moves implicitly, or
// empty. A grouped `(x)` initializes a declared return type as `T{x}`, which it does not move.
auto implicitly_moved_name(const parsed_expression& text) -> std::string_view {
    const auto& tree = text.tree();
    const auto* value = whole_expression(tree);
    return value != nullptr && value == &tree.root.children.front() && is_single_name(*value)
        ? tree.tokens[value->first].text
        : std::string_view{};
}

auto may_be_reference(const type_id& type, const scope_model& scopes, scope_point point,
                      int depth = 0) -> bool;

struct last_use_candidate final {
    const scope_entry* target = nullptr;
    last_use_kind kind = last_use_kind::move;
    // `return name;` of an initialized local or a `copy` or `move` parameter is
    // left to Cpp1's implicit move.
    bool initialized_local = false;
    // For a `move this` receiver, the type whose members are named without `this.`.
    const scope_entry* type = nullptr;
    // Mentioned by a postcondition, a use after every exit (checked after the
    // returned value is computed), so the name is live throughout the body.
    bool in_postcondition = false;
    // The postconditions are checked before a returned name is moved, unless
    // a defer holds them until the defers have run.
    bool checked_before_return = false;
};

// Finds the definite last uses of one candidate at a time, scanning backward
// from the end of its scope and tracking whether the name may be mentioned
// later (it is "live"). A mention where it is not live is a definite last use.
// A `return`, `throw`, `break` or `continue` leaves the scope, so the name is
// not live before it; a loop that the name outlives may run again, so its
// condition and next clause are never a last use, and its body is live at its
// end and at a `break` or `continue`, but not at a `return` or `throw`; an
// `if` condition is live when either branch is; a `try` body is live wherever
// a handler is.
class last_use_finder final {
public:
    last_use_finder(const ir_program& program, const scope_model& scopes,
                    const known_callees& callees, initialization_plan& plan,
                    const experiment_set& experiments, std::vector<diagnostic>& diagnostics)
        : program_{program}, scopes_{scopes}, callees_{callees}, plan_{plan},
          diagnostics_{diagnostics},
          move_only_to_known_callees_{experiments.enabled("move-only-to-known-callees")},
          comprehension_{experiments.enabled("comprehension")} {
        for (const auto& declaration : program.declarations) {
            function_expressions_.emplace(declaration.name, declaration.symbol);
        }
    }

    auto find(const last_use_candidate& candidate, const statement_list& statements,
              std::size_t begin) -> void {
        candidate_ = &candidate;
        static_cast<void>(scan(statements, begin, false));
    }

    // Records the last uses in `output` instead of the plan.
    auto find(const last_use_candidate& candidate, const statement_list& statements,
              last_use_map& output) -> void {
        output_ = &output;
        find(candidate, statements, 0);
        output_ = &plan_.last_uses;
    }

    auto find(const last_use_candidate& candidate, const text_key& key,
              const parsed_expression& text, scope_point point) -> void {
        candidate_ = &candidate;
        static_cast<void>(scan_returned(key, text, point));
    }

    // Whether the body of `function` mentions the candidate.
    auto mentioned_in(const last_use_candidate& candidate, const ir_declaration& function)
        -> bool {
        candidate_ = &candidate;
        if (const auto* body = function.function_statements.get()) return probe(body->statements);
        return probe(text_key{function.symbol, text_key::part::body},
                     expression_body_text(function.body), scopes_.inside(function.symbol));
    }

private:
    const ir_program& program_;
    const scope_model& scopes_;
    const known_callees& callees_;
    initialization_plan& plan_;
    std::vector<diagnostic>& diagnostics_;
    // The `inout` last uses reported, each once.
    std::set<std::pair<std::uint32_t, std::uint32_t>> reported_;
    last_use_map* output_ = &plan_.last_uses;
    bool move_only_to_known_callees_;
    bool comprehension_;
    std::unordered_map<std::string, symbol_id> function_expressions_;
    const last_use_candidate* candidate_ = nullptr;
    // Whether the name is live after a `return` or `throw`: in a `try` body
    // whose handler is live, or while probing.
    bool live_at_exit_ = false;
    // Whether the name is live after a `break` or `continue`: also inside a
    // loop that it outlives.
    bool live_at_jump_ = false;
    // The mentions found, so that a probe can tell whether it found one.
    std::size_t mentions_found_ = 0;
    // The mentions in a text, and the indices of those of each declaration.
    struct site_list final {
        std::vector<use_site> sites;
        std::unordered_map<const scope_entry*, std::vector<std::size_t>> by_target;
    };
    std::map<text_key, site_list> sites_;
    // For each statement list, the statements that may mention each declaration.
    std::unordered_map<const statement_list*,
                       std::unordered_map<const scope_entry*, std::vector<std::size_t>>>
        mentions_;
    // For each statement list, the indices of its defer statements.
    std::unordered_map<const statement_list*, std::vector<std::size_t>> defers_;
    std::unordered_map<const statement_list*, std::size_t> exits_;
    // Set while collecting the declarations a statement mentions.
    std::vector<const scope_entry*>* collecting_ = nullptr;
    // Whether each local or statement parameter holds a view; see `holds_view`.
    mutable std::unordered_map<const scope_entry*, bool> views_;

    // The mentions in a text at `point`, each with the declaration it names.
    // The initializer of a declaration of type `constructed`, `v: T = x` or
    // `v: T = (x, y)`, passes its values to a constructor of `T`.
    auto collect(const parsed_expression& text, const text_key& key, scope_point point,
                 std::vector<use_site>& output, const type_id* constructed) -> void {
        // The candidates of each call, which each of its arguments asks for.
        auto calls = std::unordered_map<const expression*, call_candidates>{};
        const auto candidates = [&](const mention& value) -> const call_candidates& {
            const auto* call = value.callee_of != nullptr ? value.callee_of : value.call;
            const auto found = calls.find(call);
            if (found != calls.end()) return found->second;
            return calls.emplace(call, callees_.candidates(value, point)).first->second;
        };
        // The constructor arguments of the initializer by their tokens.
        auto arguments = std::unordered_map<std::size_t, std::size_t>{};
        auto constructors = call_candidates{};
        const auto* whole = constructed != nullptr ? whole_expression(text.tree()) : nullptr;
        if (whole != nullptr) {
            const auto list = whole->kind == expression_kind::group && whole->children.size() != 1;
            const auto count = list ? whole->children.size() : 1;
            for (auto index = std::size_t{0}; index < count; ++index) {
                const auto& item = list ? whole->children[index] : *whole;
                if (is_single_name(item)) arguments.emplace(item.first, index + 1);
            }
            if (!arguments.empty()) {
                constructors = callees_.types().constructors({*constructed, point}, count);
            }
        }
        const auto passes_inout = [&](const mention& value, const scope_entry* target) {
            // A member path `x.m` passed `inout` passes a part of `x`, unless
            // a member on it is of unknown type or may be a reference, which
            // refers elsewhere.
            if (value.member_call != nullptr) {
                for (const auto* node = value.member_path;
                     node != nullptr && node->kind == expression_kind::member;
                     node = &node->children.front()) {
                    const auto type = callees_.types().type_of(*value.text, *node, point);
                    if (!type || (may_be_reference(type->type, callees_.types().scopes(),
                                                   type->point) &&
                                  !known_types::is_owning_standard(type->type))) {
                        return false;
                    }
                }
                auto whole = value;
                whole.call = value.member_call;
                whole.argument = value.member_argument;
                return known_callees::passes_inout(whole, candidates(whole));
            }
            const auto found = arguments.find(value.token);
            const auto declaration = value.text == &text.tree() && found != arguments.end();
            const auto& called = declaration ? constructors : candidates(value);
            auto argument = value;
            if (declaration) argument.argument = found->second;
            if (called.constructed == nullptr) return known_callees::passes_inout(argument, called);
            // A copy or move function takes an argument of the type, and one
            // of another type calls a constructor that takes it as it is.
            if (may_be_of(target, *called.constructed)) {
                return !called.implicitly_copied && known_callees::passes_inout(argument, called);
            }
            auto others = called;
            std::erase_if(others.functions, [](const ir_declaration* function) {
                using enum ir_declaration::special_member_kind;
                const auto kind = function->special_member;
                return kind == copy_constructor || kind == move_constructor ||
                    kind == copy_assignment || kind == move_assignment;
            });
            return known_callees::passes_inout(argument, others);
        };
        for_each_mention(text.tree(), [&](const mention& value) {
            const auto first = output.size();
            if (is_function_expression_name(value.name())) {
                add_captures(value.name(), output);
                // The captures are evaluated in the inspect alternatives holding the expression.
                for (auto site = first; site < output.size(); ++site) {
                    auto& alternatives = output[site].alternatives;
                    alternatives.insert(alternatives.begin(), value.alternatives.begin(),
                                        value.alternatives.end());
                }
            }
            else {
                const auto* target = named_at(scopes_, value.name(), point);
                const auto& tokens = value.text->tokens;
                const auto indexed = value.token + 2 < tokens.size() &&
                    tokens[value.token + 1].text == "..." && tokens[value.token + 2].text == "[";
                const auto inout = passes_inout(value, target);
                output.push_back({key, value.path, value.name(), target, value.expanded,
                                  value.function_name, false,
                                  value.subject || indexed || value.operand ||
                                      (move_only_to_known_callees_ &&
                                                    unmoved(value, target, candidates(value))) ||
                                      (!inout && known_callees::may_take_inout_this(
                                                     value, candidates(value))),
                                  value.alternatives});
                output.back().subject_of = value.subject_of;
                for (const auto& [inspect, alternative] : value.alternatives) {
                    const auto parts = inspect_alternative_of(tokens, *alternative);
                    if (parts.binding == nullptr && parts.destructuring == nullptr) {
                        output.back().after_subject.push_back(inspect);
                    }
                }
                if (inout) {
                    if (const auto at = text.position_of(value.path.front())) {
                        const auto begin = interpolated_span(text, value.path)
                            .value_or(source_span{*at, *at}).begin;
                        output.back().inout_argument = source_span{begin, begin};
                    }
                }
                if (output.back().target != nullptr) {
                    auto seen = std::vector<const scope_entry*>{};
                    add_referents(*output.back().target, key, output, seen);
                }
            }
            if (value.compile_time) {
                for (auto site = first; site < output.size(); ++site) output[site].compile_time = true;
            }
        });
    }

    // Whether `target` may be of type `constructed`: its type is unknown, that type
    // or a type with bases.
    [[nodiscard]] auto may_be_of(const scope_entry* target, const scope_entry& constructed) const
        -> bool {
        const auto& types = callees_.types();
        const auto type = target != nullptr ? types.type_of(*target) : std::nullopt;
        if (!type) return true;
        if (types.is_scalar(*type)) return false;
        const auto* declared = types.declared_type(*type);
        if (declared != nullptr) declared = scopes_.aliased(*declared);
        return declared == nullptr || declared == &constructed || !declared->bases.empty();
    }

    // Whether a mention is a whole argument of a call whose callee is not
    // known to take it by value or rvalue reference: a function or type of
    // this program whose viable overloads or constructors all have a `copy`,
    // `move` or `forward` parameter there. A typed value `:T = x` is not a
    // call. The receiver of a UFCS call `x.f()` is its first
    // argument, which a `move this` member function takes by value, and so
    // is the implicit `this` of an unqualified member call `f()`.
    [[nodiscard]] static auto unmoved(const mention& value, const scope_entry* target,
                                      const call_candidates& candidates) -> bool {
        if (value.callee_of != nullptr) {
            return target != nullptr && target->kind == scope_model::entry_kind::function &&
                !known_callees::passes_by_value(value, candidates);
        }
        return value.call != nullptr && value.call->kind == expression_kind::call &&
            !known_callees::passes_by_value(value, candidates);
    }

    // A binding refers to its pattern test's subject, and an `in`, `inout` or
    // `forward` statement parameter and a local or statement parameter whose
    // type is visibly a reference to its initializer, so a mention of it is also an unmoved use
    // of the names the subject mentions. `seen` holds the bindings whose
    // subjects were added.
    auto add_referents(const scope_entry& binding, const text_key& key,
                       std::vector<use_site>& output,
                       std::vector<const scope_entry*>& seen) -> void {
        if (std::ranges::find(seen, &binding) != seen.end()) return;
        seen.push_back(&binding);
        const auto* declaring = binding.declaring_statement;
        const auto* condition = declaring != nullptr ? condition_of(*declaring) : nullptr;
        const auto* initializer = declaring != nullptr ? let_else_initializer(*declaring)
                                                       : nullptr;
        const auto* parameter = declaring != nullptr
            ? referring_parameter(*declaring, binding) : nullptr;
        const auto* reference = declaring != nullptr && initializer == nullptr
            ? reference_initializer(*declaring, binding) : nullptr;
        if (condition == nullptr && initializer == nullptr && parameter == nullptr &&
            reference == nullptr) {
            return;
        }
        const auto& tree = (condition != nullptr ? condition
                            : initializer != nullptr ? initializer
                            : reference != nullptr ? reference
                                                   : &parameter->initializer)->tree();
        // A let-else name refers into the value its initializer casts.
        const auto* subject = condition != nullptr
            ? bound_subject(tree, tree.root, binding.name).first
            : initializer != nullptr ? &tree.root.children.front().children[0]
                                     : &tree.root;
        if (subject == nullptr) return;
        const auto point = parameter != nullptr ? scopes_.at(*parameter) : scopes_.at(*declaring);
        for_each_mention(tree, [&](const mention& value) {
            const auto at = value.path.front();
            if (at < subject->first || at >= subject->last) return;
            const auto* target = scopes_.lookup(value.name(), point);
            output.push_back({key, value.path, value.name(), target, false, false, false, true});
            if (target != nullptr) add_referents(*target, key, output, seen);
        }, &program_.function_expressions);
    }

    // The initializer of the local that `value` declares when its type is
    // visibly a reference or the initializer holds a comprehension, which
    // refers to the objects the initializer names.
    [[nodiscard]] auto reference_initializer(const statement& value,
                                             const scope_entry& entry) const
        -> const parsed_expression* {
        const auto* form = std::get_if<statement::declaration_form>(&value.form);
        if (form == nullptr || !form->declaration) return nullptr;
        const auto& data = *form->declaration;
        return data.kind == declaration_kind::object && !data.is_alias &&
                !data.initializer.empty() &&
                (is_reference_type(data.type, scopes_, scopes_.at(value)) || holds_view(entry))
            ? &data.initializer : nullptr;
    }

    // Whether `text`, at `point`, holds a for-comprehension or names a local
    // or statement parameter whose initializer does, also through a capture:
    // a view whose lambdas refer to the names the comprehension mentions.
    [[nodiscard]] auto holds_view(const parsed_expression& text, scope_point point) const
        -> bool {
        if (holds_comprehension(text.tree().root)) return true;
        auto found = false;
        for_each_mention(text.tree(), [&](const mention& value) {
            const auto* target = found ? nullptr : scopes_.lookup(value.name(), point);
            if (target != nullptr) found = holds_view(*target);
        }, &program_.function_expressions);
        return found;
    }

    [[nodiscard]] auto holds_view(const scope_entry& entry) const -> bool {
        if (!comprehension_) return false;
        if (const auto known = views_.find(&entry); known != views_.end()) return known->second;
        views_[&entry] = false;
        const auto* declaring = entry.declaring_statement;
        if (declaring == nullptr) return false;
        auto result = false;
        if (const auto* form = std::get_if<statement::declaration_form>(&declaring->form)) {
            if (form->declaration && form->declaration->kind == declaration_kind::object &&
                !form->declaration->initializer.empty()) {
                result = holds_view(form->declaration->initializer, scopes_.at(*declaring));
            }
        }
        else if (const auto* block = std::get_if<statement::block_form>(&declaring->form)) {
            for (const auto& parameter : block->parameters) {
                if (&parameter.value == entry.declared_parameter) {
                    result = holds_view(parameter.initializer, scopes_.at(parameter));
                }
            }
        }
        views_[&entry] = result;
        return result;
    }

    // The `in`, `inout` or `forward` statement parameter of `block` that
    // `entry` declares, or one whose type is visibly a reference or whose
    // initializer holds a comprehension, which refers to the objects its
    // initializer names.
    [[nodiscard]] auto referring_parameter(const statement& block,
                                           const scope_entry& entry) const
        -> const initialized_parameter* {
        const auto* form = std::get_if<statement::block_form>(&block.form);
        if (form == nullptr || entry.kind != scope_model::entry_kind::statement_parameter) {
            return nullptr;
        }
        for (const auto& parameter : form->parameters) {
            if (&parameter.value != entry.declared_parameter) continue;
            const auto passing = parameter.value.passing;
            const auto owns = passing == passing_style::copy || passing == passing_style::move ||
                passing == passing_style::out;
            return owns && !is_reference_type(parameter.value.type, scopes_, scopes_.at(parameter)) &&
                    !holds_view(entry)
                ? nullptr : &parameter;
        }
        return nullptr;
    }

    // A function expression's captures are mentions where it appears.
    auto add_captures(std::string_view name, std::vector<use_site>& output) -> void {
        const auto* found = find_function_expression(program_.function_expressions, name);
        const auto symbol = function_expressions_.find(std::string{name});
        if (found == nullptr || symbol == function_expressions_.end()) {
            return;
        }
        const auto point = scopes_.outside(symbol->second);
        for (auto index = std::size_t{0}; index < found->captures.size(); ++index) {
            const auto& captured = sites({symbol->second, text_key::part::capture,
                                          static_cast<std::uint32_t>(index)},
                                         found->captures[index].expression, point);
            output.insert(output.end(), captured.sites.begin(), captured.sites.end());
        }
    }

    auto sites(const text_key& key, const parsed_expression& text, scope_point point,
               const type_id* constructed = nullptr) -> const site_list& {
        if (const auto found = sites_.find(key); found != sites_.end()) return found->second;
        auto& result = sites_[key];
        collect(text, key, point, result.sites, constructed);
        for (auto index = std::size_t{0}; index < result.sites.size(); ++index) {
            const auto* target = result.sites[index].target;
            if (target != nullptr) result.by_target[target].push_back(index);
        }
        return result;
    }

    [[nodiscard]] auto matches(const use_site& site) const -> bool {
        if (site.target == nullptr) return false;
        if (site.target == candidate_->target) return true;
        return candidate_->type != nullptr && !site.function_name &&
            object_member(scopes_, *site.target, *candidate_->type);
    }

    // Records the last mention in `sites` unless `live`, `returned` or it is not
    // safe to move. Returns whether the name is live before `sites`. A
    // postcondition does not use a returned name later, since it is checked first.
    auto scan_sites(const site_list& listed, bool live, bool returned,
                    bool checked_before = false) -> bool {
        const auto& sites = listed.sites;
        if (collecting_ != nullptr) {
            for (const auto& site : sites) {
                if (site.target != nullptr) collecting_->push_back(site.target);
            }
            return false;
        }
        static const auto none = std::vector<std::size_t>{};
        const auto of_target = [&](const scope_entry* target) -> const std::vector<std::size_t>& {
            const auto found = listed.by_target.find(target);
            return found != listed.by_target.end() ? found->second : none;
        };
        auto uses = std::vector<const use_site*>{};
        if (candidate_->type == nullptr) {
            for (const auto index : of_target(candidate_->target)) {
                if (!sites[index].compile_time) uses.push_back(&sites[index]);
            }
        }
        else {
            for (const auto& site : sites) {
                if (matches(site) && !site.compile_time) uses.push_back(&site);
            }
        }
        if (uses.empty()) return live;
        ++mentions_found_;
        if (live || returned || (candidate_->in_postcondition && !checked_before)) return true;
        // A definite last use is the only use of the name in its statement,
        // except for uses in other alternatives of an inspect, which are not
        // evaluated with it, so each alternative may hold one. Of the members
        // of a `move this` receiver, it is one mentioned last on its path.
        for (auto index = std::size_t{0}; index < uses.size(); ++index) {
            const auto* use = uses[index];
            if (std::any_of(uses.begin() + static_cast<std::ptrdiff_t>(index) + 1, uses.end(),
                            [&](const use_site* later) { return !exclusive(*later, *use); })) {
                continue;
            }
            // The subject of an inspect whose alternative holds the use is
            // evaluated before it.
            const auto alone = std::ranges::none_of(of_target(use->target),
                [&](std::size_t index) {
                    const auto& site = sites[index];
                    return &site != use && !site.compile_time && !exclusive(site, *use) &&
                        !(site.subject_of != nullptr &&
                          std::ranges::find(use->after_subject, site.subject_of) !=
                              use->after_subject.end());
                });
            // A pack parameter in its own expansion names each element once.
            const auto pack = use->target->declared_parameter != nullptr &&
                use->target->declared_parameter->is_variadic;
            if (!alone || (use->expanded && !pack) || use->unmoved_argument) continue;
            // The object itself, or a call of a member function, overlaps every
            // member, so it does not move beside another use of the object.
            const auto whole = [&](const use_site& site) {
                return site.target == candidate_->target ||
                    site.target->kind == scope_model::entry_kind::function;
            };
            if (candidate_->kind == last_use_kind::this_member &&
                std::ranges::any_of(uses, [&](const use_site* other) {
                    return other != use && !exclusive(*other, *use) &&
                        (whole(*other) || whole(*use));
                })) {
                continue;
            }
            const auto kind = candidate_->kind == last_use_kind::this_member &&
                    use->target == candidate_->target
                ? last_use_kind::move : candidate_->kind;
            // An rvalue does not bind to an `inout` parameter, and the value
            // the callee leaves would be discarded.
            if (use->inout_argument && moves_object(*use)) {
                const auto at = use->inout_argument->begin;
                const auto& name = use->target->kind == scope_model::entry_kind::function
                    ? std::string{"this"} : use->name;
                if (reported_.insert({at.line, at.column}).second) {
                    diagnostics_.push_back({"inout-last-use", diagnostic_severity::error,
                        *use->inout_argument,
                        "'" + name + "' is passed 'inout' at its last use, so the value "
                        "the call leaves in it is never used - to discard it, add '_ = " +
                        (pack ? "(" + name + ", ...)" : name) + ";' after the call"});
                }
                continue;
            }
            (*output_)[use->text].push_back({use->path, use->name, kind});
        }
        return true;
    }

    // Whether the last use `use` moves an object: a moved name, or a `move
    // this` receiver, as itself, `f()` or a member whose declared type is
    // an object type as for a forwarded name. Another member may be a
    // reference, which stays an lvalue.
    [[nodiscard]] auto moves_object(const use_site& use) const -> bool {
        if (candidate_->kind == last_use_kind::move) return true;
        if (candidate_->kind == last_use_kind::forward) {
            // A `forward` parameter is a reference, which binds as it was
            // passed, unless it is a statement parameter constructed from a list.
            const auto* parameter = use.target->declared_parameter;
            const auto* declaring = use.target->declaring_statement;
            const auto constructed = [&] {
                if (declaring == nullptr || declaring->kind != statement_kind::block) return false;
                const auto& parameters = declaring->as<statement::block_form>().parameters;
                return std::ranges::any_of(parameters, [&](const initialized_parameter& value) {
                    return &value.value == parameter && constructs_from_list(value);
                });
            };
            if (use.target != candidate_->target ||
                (parameter != nullptr && parameter->passing == passing_style::forward &&
                 !constructed())) {
                return false;
            }
            // A destructured name has its element's type, which may be a reference.
            if (declaring != nullptr &&
                declaring->kind == statement_kind::destructuring_statement) {
                const auto known = callees_.types().type_of(*use.target);
                return known && forwards_object(known->type, known->point);
            }
            return forwards_object(use.target->type, {use.target->scope, use.target->ordinal});
        }
        if (candidate_->kind != last_use_kind::this_member) return false;
        const auto& target = *use.target;
        using enum scope_model::entry_kind;
        const auto point = scope_point{target.scope, target.ordinal};
        return &target == candidate_->target || target.kind == function ||
            (target.kind == object && (!may_be_reference(target.type, scopes_, point) ||
                                       forwards_object(target.type, point)));
    }

    // Whether forwarding a name of `type` moves an object: its type is not
    // visibly a reference, nor one that a template argument, `decltype` or a
    // template specialization decides, as `std::vector<T>::reference` or an
    // alias template's `std::add_lvalue_reference_t<int>`; a Cpp1 name such
    // as `std::string` is taken for an object type, as is a specialization of
    // a type template declared here or of a standard class template.
    [[nodiscard]] auto forwards_object(const type_id& type, scope_point point) const -> bool {
        const auto* core = &type;
        while (core->kind == type_kind::constant && !core->children.empty()) {
            core = &core->children.front();
        }
        if (core->kind != type_kind::name || core->components.empty() || core->is_dependent ||
            is_reference_type(*core, scopes_, point)) {
            return false;
        }
        for (auto index = std::size_t{0}; index + 1 < core->components.size(); ++index) {
            if (core->components[index].has_arguments) return false;
        }
        auto name = std::string{core->is_global ? "::" : ""};
        for (auto index = std::size_t{0}; index < core->components.size(); ++index) {
            if (index != 0) name += "::";
            name += core->components[index].identifier;
        }
        const auto* entry = scopes_.lookup(name, point);
        if (entry != nullptr) entry = scopes_.resolve(*entry);
        if (!core->components.back().has_arguments) {
            return entry == nullptr || entry->kind != scope_model::entry_kind::template_parameter;
        }
        if (entry != nullptr) {
            return entry->kind == scope_model::entry_kind::type && entry->alias.empty();
        }
        static const auto standard = std::set<std::string_view>{
            "array", "atomic", "basic_string", "basic_string_view", "bitset", "complex", "deque",
            "expected", "forward_list", "function", "initializer_list", "list", "map",
            "move_only_function", "multimap", "multiset", "optional", "pair", "priority_queue",
            "queue", "set", "shared_ptr", "span", "stack", "tuple", "unique_ptr",
            "unordered_map", "unordered_multimap", "unordered_multiset", "unordered_set",
            "variant", "vector", "weak_ptr"};
        return core->components.size() == 2 && core->components.front().identifier == "std" &&
            standard.contains(core->components.back().identifier);
    }

    auto scan_text(const text_key& key, const parsed_expression& text, scope_point point,
                   bool live, bool returned = false, const type_id* constructed = nullptr)
        -> bool {
        return scan_sites(sites(key, text, point, constructed), live, returned);
    }

    // Scans a returned `text`: a name, grouped or not, is returned after the
    // postconditions are checked, and one not grouped is left to Cpp1's implicit move.
    auto scan_returned(const text_key& key, const parsed_expression& text, scope_point point)
        -> bool {
        const auto* value = whole_expression(text.tree());
        const auto checked_before = candidate_->checked_before_return && value != nullptr &&
            is_single_name(*value) && text.tree().tokens[value->first].text == candidate_->target->name;
        return scan_sites(sites(key, text, point), live_at_exit_,
                          returns_candidate(text), checked_before);
    }

    // Whether `statements` mention the name, recording no last use there.
    auto probe(const statement_list& statements) -> bool {
        const auto saved = std::pair{live_at_exit_, live_at_jump_};
        const auto before = mentions_found_;
        live_at_exit_ = live_at_jump_ = true;
        static_cast<void>(scan(statements, 0, true));
        std::tie(live_at_exit_, live_at_jump_) = saved;
        return mentions_found_ != before;
    }

    // Returns whether the body of a loop the name outlives mentions it. The
    // body is live at its end and at a `break` or `continue`.
    auto scan_loop_body(const statement_list& body) -> bool {
        const auto saved = live_at_jump_;
        const auto before = mentions_found_;
        live_at_jump_ = true;
        static_cast<void>(scan(body, 0, true));
        live_at_jump_ = saved;
        return mentions_found_ != before;
    }

    auto probe(const text_key& key, const auto& text, scope_point point) -> bool {
        const auto before = mentions_found_;
        static_cast<void>(scan_text(key, text, point, true));
        return mentions_found_ != before;
    }

    [[nodiscard]] auto returns_candidate(const parsed_expression& text) const -> bool {
        return candidate_->initialized_local &&
            implicitly_moved_name(text) == candidate_->target->name;
    }

    // Returns whether the name is live before `statements`, given `live` after
    // them. A statement that mentions no declaration the candidate matches is skipped.
    auto scan(const statement_list& statements, std::size_t begin, bool live) -> bool {
        // A nested list's mentions are collected once.
        if (collecting_ != nullptr && begin == 0) {
            for (const auto& [target, indices] : mentions_in(statements)) {
                collecting_->push_back(target);
            }
            return false;
        }
        // A defer body runs at every exit of the block, so a name it mentions
        // has no last use in the block.
        if (collecting_ == nullptr) {
            for (const auto index : defers_in(statements)) {
                if (index >= begin && scan(*statements[index], false)) return true;
            }
        }
        // The statements after the first exit are never reached.
        const auto end = collecting_ == nullptr ? first_exit(statements) : statements.size();
        if (end < statements.size()) {
            if (end < begin) return live;
            live = scan(*statements[end], live);
        }
        if (collecting_ != nullptr || candidate_->type != nullptr) {
            for (auto index = end; index-- > begin;) live = scan(*statements[index], live);
            return live;
        }
        const auto& mentions = mentions_in(statements);
        const auto found = mentions.find(candidate_->target);
        if (found == mentions.end()) return live;
        for (auto index = found->second.rbegin();
             index != found->second.rend() && *index >= begin; ++index) {
            if (*index < end) live = scan(*statements[*index], live);
        }
        return live;
    }

    // The index of the first `return`, `throw`, `break` or `continue` in
    // `statements`, or their size.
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

    [[nodiscard]] static auto is_exit(const statement& value) -> bool {
        switch (value.kind) {
        case statement_kind::return_statement:
        case statement_kind::break_statement:
        case statement_kind::continue_statement:
            return true;
        case statement_kind::expression:
        case statement_kind::discard_statement: {
            const auto& tokens = value.as<statement::expression_form>().text.tree().tokens;
            return !tokens.empty() && tokens.front().text == "throw";
        }
        default:
            return false;
        }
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

    auto mentions_in(const statement_list& statements)
        -> const std::unordered_map<const scope_entry*, std::vector<std::size_t>>& {
        if (const auto found = mentions_.find(&statements); found != mentions_.end()) {
            return found->second;
        }
        auto result = std::unordered_map<const scope_entry*, std::vector<std::size_t>>{};
        auto targets = std::vector<const scope_entry*>{};
        auto* const saved = collecting_;
        collecting_ = &targets;
        for (auto index = std::size_t{0}; index < statements.size(); ++index) {
            targets.clear();
            static_cast<void>(scan(*statements[index], false));
            std::sort(targets.begin(), targets.end(), std::less<>{});
            targets.erase(std::unique(targets.begin(), targets.end()), targets.end());
            for (const auto* target : targets) result[target].push_back(index);
        }
        collecting_ = saved;
        return mentions_[&statements] = std::move(result);
    }

    // Returns whether the name is live before `value`, given `live` after it.
    auto scan(const statement& value, bool live) -> bool {
        using enum text_key::part;
        const auto point = scopes_.at(value);
        const auto key = [&](text_key::part which, std::size_t index = 0) {
            return statement_key(value, which, index);
        };
        switch (value.kind) {
        case statement_kind::declaration_statement: {
            const auto& form = value.as<statement::declaration_form>();
            if (!form.declaration) return scan_text(key(text), form.text, point, live);
            const auto& data = *form.declaration;
            if (data.kind != declaration_kind::object || data.is_alias ||
                data.initializer.empty()) {
                return live;
            }
            // A let-else `else` block runs after the initializer and leaves.
            if (form.is_let_else) live = scan(form.else_body, 0, live_at_exit_) || live;
            return scan_text(key(initializer), data.initializer, point, live, false,
                             data.type.is_wildcard() ? nullptr : &data.type);
        }
        case statement_kind::destructuring_statement: {
            const auto& form = value.as<statement::destructuring_form>();
            if (form.is_let_else) live = scan(form.else_body, 0, live_at_exit_) || live;
            return scan_text(key(initializer), form.initializer, point, live);
        }
        case statement_kind::expression:
        case statement_kind::discard_statement: {
            return scan_text(key(text), value.as<statement::expression_form>().text, point,
                             is_exit(value) ? live_at_exit_ : live);
        }
        case statement_kind::return_statement: {
            return scan_returned(key(text), value.as<statement::expression_form>().text, point);
        }
        case statement_kind::block:
        case statement_kind::unsafe_block: {
            const auto& form = value.as<statement::block_form>();
            live = scan(form.body, 0, live);
            for (auto index = form.parameters.size(); index-- > 0;) {
                const auto& parameter = form.parameters[index];
                const auto point = scopes_.at(parameter);
                // An `inout` or `out` parameter binds its initializer as an lvalue.
                const auto passing = parameter.value.passing;
                const auto initializer_key = key(text_key::part::parameter, index);
                live = passing == passing_style::inout || passing == passing_style::out
                    ? probe(initializer_key, parameter.initializer, point) || live
                    : scan_text(initializer_key, parameter.initializer, point, live);
            }
            return live;
        }
        case statement_kind::defer_statement:
            // The body runs when the enclosing block exits, after every
            // other statement of that block.
            return probe(value.as<statement::block_form>().body) || live;
        case statement_kind::try_statement: {
            // A handler may run after any point of the try body.
            const auto& form = value.as<statement::block_form>();
            auto handler_live = false;
            for (const auto& handler : form.handlers) {
                handler_live = scan(handler.body, 0, live) || handler_live;
            }
            const auto saved = std::pair{live_at_exit_, live_at_jump_};
            live_at_exit_ = live_at_exit_ || handler_live;
            live_at_jump_ = live_at_jump_ || handler_live;
            live = scan(form.body, 0, live || handler_live);
            std::tie(live_at_exit_, live_at_jump_) = saved;
            return live;
        }
        case statement_kind::if_statement: {
            const auto& form = value.as<statement::if_form>();
            const auto in_else = scan(form.else_body, 0, live);
            const auto in_then = scan(form.body, 0, live);
            return scan_text(key(condition), form.condition, point, in_else || in_then);
        }
        case statement_kind::while_statement:
        case statement_kind::do_statement: {
            const auto& form = value.as<statement::loop_form>();
            return probe(key(condition), form.condition, point) ||
                probe(key(next), form.next, point) || scan_loop_body(form.body) || live;
        }
        case statement_kind::for_statement: {
            const auto& form = value.as<statement::loop_form>();
            if (probe(key(next), form.next, point) || scan_loop_body(form.body)) return true;
            return scan_text(key(condition), form.condition, point, live);
        }
        case statement_kind::contract_statement: {
            const auto& form = value.as<statement::contract_form>();
            // A mention is a use that is never moved.
            auto mentioned = probe(key(message), form.message, point) ||
                probe(key(condition), form.condition, point) ||
                probe(key(group), contract_group_text(form), point);
            for (auto index = std::size_t{0}; !mentioned && index < form.flags.size(); ++index) {
                mentioned = probe(key(flag, index), form.flags[index], point);
            }
            return live || mentioned;
        }
        case statement_kind::break_statement:
        case statement_kind::continue_statement:
            return live_at_jump_;
        case statement_kind::using_declaration:
            break;
        }
        return live;
    }
};

// Whether a declared type is or may be a Cpp1 reference: `cpp1_ref<T>`, a
// `decltype`, a template type parameter, which may be given explicitly as a
// reference, or a type depending on one, a type this translation unit does
// not declare, such as the Cpp1 alias `std::vector<T>::reference` or one a
// using-declaration names, or an alias of these.
auto may_be_reference(const type_id& type, const scope_model& scopes, scope_point point,
                      int depth) -> bool {
    if (depth > 8) return false;
    if (type.kind == type_kind::reference || type.kind == type_kind::decltype_of ||
        type.kind == type_kind::cpp1) {
        return true;
    }
    if (type.kind == type_kind::constant) {
        return !type.children.empty() &&
            may_be_reference(type.children.front(), scopes, point, depth);
    }
    if (type.kind != type_kind::name || type.components.empty()) return false;
    const auto& last = type.components.back().identifier;
    if (type.is_dependent || last == "cpp1_ref" || last == "cpp1_rvalue_ref") return true;
    // A qualified name is looked up through this translation unit's scopes;
    // a member of a template specialization, such as `Box<int>::Inner`, is not.
    auto name = std::string{type.is_global ? "::" : ""};
    for (auto index = std::size_t{0}; index < type.components.size(); ++index) {
        const auto& component = type.components[index];
        if (index + 1 < type.components.size() && component.has_arguments) return true;
        if (index != 0) name += "::";
        name += component.identifier;
    }
    const auto* entry = scopes.lookup(name, point);
    if (entry != nullptr) entry = scopes.resolve(*entry);
    // An unresolved using-declaration names a Cpp1 declaration.
    if (entry == nullptr || entry->kind == scope_model::entry_kind::using_name) return true;
    if (entry->kind == scope_model::entry_kind::template_parameter) return true;
    return entry->kind == scope_model::entry_kind::type && !entry->alias.empty() &&
        may_be_reference(parse_type(entry->alias), scopes, {entry->scope, entry->ordinal},
                         depth + 1);
}

// How a parameter's definite last use passes it on: a `copy` or `move` parameter
// is moved unless its type may be a reference, and a `forward` one is forwarded.
auto movable_kind(const parameter& value, const scope_model& scopes)
    -> std::optional<last_use_kind> {
    if (value.passing == passing_style::forward) return last_use_kind::forward;
    if (value.passing != passing_style::copy && value.passing != passing_style::move) {
        return std::nullopt;
    }
    const auto* entry = scopes.declared_as(value);
    return entry != nullptr &&
            may_be_reference(value.type, scopes, {entry->scope, entry->ordinal})
        ? last_use_kind::forward : last_use_kind::move;
}

// `guard`-prefixed names are never moved or forwarded; their destruction is their last use.
auto movable_name(std::string_view name) -> bool {
    return !name.empty() && name != "_" && name != "this" && !name.starts_with("guard");
}

// The locals and statement and catch parameters declared in `statements`, with their scopes.
auto find_local_last_uses(last_use_finder& finder, const scope_model& scopes,
                          const statement_list& statements) -> void {
    for (auto index = std::size_t{0}; index < statements.size(); ++index) {
        const auto& statement = *statements[index];
        if (const auto* form = std::get_if<statement::declaration_form>(&statement.form)) {
            if (form->declaration) {
                const auto& data = *form->declaration;
                const auto* entry = scopes.declared_by(statement);
                // A let-else name refers into its value, and a reference refers
                // to another object, which only forwarding leaves alone. A
                // deferred local is held by value, never as a reference.
                const auto kind = form->is_let_else ||
                        (entry != nullptr && !data.initializer.empty() &&
                         may_be_reference(data.type, scopes, scopes.at(statement)))
                    ? last_use_kind::forward : last_use_kind::move;
                // A `static` local outlives the call, so no use of it is a last use.
                if (entry != nullptr && data.kind == declaration_kind::object && !data.is_alias &&
                    !data.is_static && !data.is_named_return && movable_name(data.name)) {
                    finder.find({entry, kind, !data.initializer.empty() && !form->is_let_else,
                                 nullptr},
                                statements, index + 1);
                }
            }
        }
        else if (const auto* form = std::get_if<statement::destructuring_form>(&statement.form)) {
            // A binding may name an element of a reference, which only forwarding
            // leaves alone, and is not moved implicitly by `return`. A let-else
            // binding names an element of its value, and is never moved.
            for (const auto& binding : form->bindings) {
                const auto* entry = scopes.declared_by(binding);
                if (entry != nullptr && !form->is_let_else &&
                    movable_name(binding.name)) {
                    finder.find({entry, last_use_kind::forward, false, nullptr}, statements,
                                index + 1);
                }
            }
        }
        else if (const auto* form = std::get_if<statement::block_form>(&statement.form)) {
            for (const auto& parameter : form->parameters) {
                const auto kind = movable_kind(parameter.value, scopes);
                const auto* entry = scopes.declared_as(parameter.value);
                if (entry != nullptr && kind && movable_name(parameter.value.name)) {
                    finder.find({entry, *kind, true, nullptr}, form->body, 0);
                }
            }
            for (const auto& handler : form->handlers) {
                const auto kind = movable_kind(handler.caught, scopes);
                const auto* entry = scopes.declared_as(handler.caught);
                if (entry != nullptr && kind && movable_name(handler.caught.name)) {
                    finder.find({entry, *kind, true, nullptr}, handler.body, 0);
                }
            }
        }
        if (const auto* condition = condition_of(statement)) {
            // An `as` binding may bind a temporary, which only forwarding moves;
            // a destructured name is an element of the subject.
            const auto& body = statement.is<statement::if_form>()
                ? statement.as<statement::if_form>().body
                : statement.as<statement::loop_form>().body;
            const auto& bindings = statement.is<statement::if_form>()
                ? statement.as<statement::if_form>().bindings
                : statement.as<statement::loop_form>().bindings;
            for (const auto& binding : bindings) {
                const auto* entry = scopes.declared_by(binding);
                const auto& tree = condition->tree();
                if (entry != nullptr && bound_subject(tree, tree.root, binding.name).second &&
                    movable_name(binding.name)) {
                    finder.find({entry, last_use_kind::forward, false, nullptr}, body, 0);
                }
            }
        }
        if (const auto* form = std::get_if<statement::loop_form>(&statement.form)) {
            const auto kind = form->range_parameter
                ? movable_kind(*form->range_parameter, scopes) : std::nullopt;
            const auto* entry = kind ? scopes.declared_as(*form->range_parameter) : nullptr;
            if (entry != nullptr && movable_name(form->range_parameter->name)) {
                finder.find({entry, *kind,
                             form->range_parameter->passing != passing_style::forward, nullptr},
                            form->body, 0);
            }
        }
        for_each_nested_list(statement, [&](const statement_list& nested) {
            find_local_last_uses(finder, scopes, nested);
        });
    }
}

// Whether a checked postcondition of `declaration` has a mention that
// `named` accepts, in a constructor also by a capture, which follows the
// member initializers.
auto in_postcondition(const ir_declaration& declaration, const auto& named) -> bool {
    const auto mentions = [&](const parsed_expression& text) {
        auto found = false;
        for_each_mention(text.tree(), [&](const mention& value) {
            found = found || named(value);
        });
        return found;
    };
    return std::any_of(declaration.contracts.begin(), declaration.contracts.end(),
        [&](const function_contract& contract) {
            return contract.is_post && contract.group != "unevaluated" &&
                (mentions(contract.condition) || mentions(contract.message) ||
                 mentions(contract_group_text(contract)) ||
                 std::any_of(contract.flags.begin(), contract.flags.end(), mentions) ||
                 (is_constructor(declaration) &&
                  std::any_of(contract.captures.begin(), contract.captures.end(),
                      [&](const auto& capture) { return mentions(capture.expression); })));
        });
}

// The member `m` of `x.m` when token `index` is its object `x`, unless it is called.
auto accessed_member(const expression_text& text, std::size_t index)
    -> std::optional<std::string> {
    const auto find = [&](const auto& self, const expression& node,
                          bool callee) -> std::optional<std::string> {
        if (node.kind == expression_kind::member && text.tokens[node.op].text == "." &&
            is_single_name(node.children[0]) && node.first == index) {
            const auto& member = text.tokens[node.children[1].first];
            if (callee || member.kind != expression_token_kind::identifier) return std::nullopt;
            return member.text;
        }
        for (auto child = std::size_t{0}; child < node.children.size(); ++child) {
            const auto& value = node.children[child];
            if (value.first > index || value.last <= index) continue;
            return self(self, value, node.kind == expression_kind::call && child == 0 &&
                                         text.tokens[node.op].text == "(");
        }
        return std::nullopt;
    };
    return find(find, text.root, false);
}

// Member initializers run in declaration order, so a generated copy from `that`
// may follow a leading `member = value;` statement. A last use of `that` there
// is not moved when a later generated initializer reads the same part of `that`.
auto keep_generated_reads(const ir_declaration& function,
                          last_use_map& uses) -> void {
    const auto sources = initializer_sources{function};
    for (const auto* list : {&function.member_initializers, &function.that_assignments}) {
        // What the generated initializers after the current one read of `that`.
        auto reads_base = false;
        auto reads_member = false;
        auto read_values = std::set<std::string, std::less<>>{};
        for (auto initializer = list->rbegin(); initializer != list->rend(); ++initializer) {
            if (!initializer->source) {
                if (initializer->is_base) {
                    reads_base = reads_base ||
                        (initializer->value == "that" && !initializer->move_that);
                }
                else {
                    reads_member = reads_member || initializer->value.starts_with("that.");
                    read_values.insert(initializer->value);
                }
                continue;
            }
            const auto* source = sources.find(*initializer);
            if (source == nullptr) continue;
            const auto& text = source->as<statement::expression_form>().text;
            const auto found = uses.find(statement_key(*source));
            if (found == uses.end()) continue;
            std::erase_if(found->second, [&](const last_use& use) {
                const auto member = use.path.size() == 1
                    ? accessed_member(text.tree(), use.path.front()) : std::nullopt;
                return reads_base ||
                    (member ? read_values.contains("that." + cpp1_identifier(*member))
                            : reads_member);
            });
            if (found->second.empty()) uses.erase(found);
        }
    }
}

auto find_last_uses(const ir_program& program, const scope_model& scopes,
                    const known_callees& callees, initialization_plan& plan,
                    const experiment_set& experiments, std::vector<diagnostic>& diagnostics)
    -> void {
    auto finder = last_use_finder{program, scopes, callees, plan, experiments, diagnostics};
    auto visited = std::set<const function_body*>{};
    const auto visit = [&](const auto& self, const ir_declaration& declaration) -> void {
        for (const auto& member : declaration.members) self(self, member);
        if (declaration.kind != declaration_kind::function) return;
        const auto* body = declaration.function_statements.get();
        const auto expression_body = body == nullptr && !declaration.body.empty() &&
            declaration.symbol != invalid_symbol;
        if (body == nullptr && !expression_body) return;
        const auto first_visit = body == nullptr || visited.insert(body).second;

        // A returned name is left to Cpp1's implicit move; where the return type is
        // `decltype(auto)`, the result of `cpp2::move(x)` would be a reference to `x`.
        auto candidates = std::vector<last_use_candidate>{};
        const auto checked_before_return = body == nullptr || !ir_detail::has_defer(body->statements);
        for (const auto& parameter : declaration.parameters) {
            const auto kind = movable_kind(parameter, scopes);
            const auto* entry = scopes.declared_as(parameter);
            if (entry != nullptr && kind && movable_name(parameter.name)) {
                candidates.push_back({entry, *kind, parameter.passing != passing_style::forward,
                                      nullptr, in_postcondition(declaration,
                                          [&](const mention& value) {
                                              return value.name() == parameter.name;
                                          }), checked_before_return});
            }
        }
        const auto inside = scopes.inside(declaration.symbol);
        if (const auto* type = scopes.enclosing_type(inside);
            type != nullptr && declaration.is_type_member &&
            has_receiver(declaration, passing_style::move)) {
            // A function expression in the function captures `this` by
            // reference, so after one that names a member, the object may be
            // read wherever it is called: no member is moved.
            const auto* self = scopes.declared_as(declaration.parameters.front());
            // A postcondition that mentions a member uses the object after every exit.
            const auto candidate = last_use_candidate{self, last_use_kind::this_member, false, type,
                in_postcondition(declaration, [&](const mention& value) {
                    const auto* target = named_at(scopes, value.name(), inside);
                    return target != nullptr &&
                        (target == self || object_member(scopes, *target, *type));
                })};
            if (self != nullptr && std::ranges::none_of(program.declarations,
                    [&](const ir_declaration& lambda) {
                        return is_function_expression_name(lambda.name) &&
                            ir_detail::inside_any({declaration.span}, lambda.span) &&
                            finder.mentioned_in(candidate, lambda);
                    })) {
                candidates.push_back(candidate);
            }
        }
        if (body != nullptr) {
            for (auto candidate : candidates) {
                if (candidate.target->name != "that") {
                    if (first_visit) finder.find(candidate, body->statements, 0);
                }
                else if (!body->statements.empty() && declaration.symbol != invalid_symbol) {
                    // The body's mentions name the `that` of the function whose scope holds it.
                    candidate.target =
                        scopes.lookup("that", scopes.at(*body->statements.front()));
                    if (candidate.target == nullptr) continue;
                    auto& uses = plan.that_last_uses[declaration.symbol];
                    finder.find(candidate, body->statements, uses);
                    keep_generated_reads(declaration, uses);
                }
            }
            if (first_visit) find_local_last_uses(finder, scopes, body->statements);
            return;
        }
        const auto text = expression_body_text(declaration.body);
        const auto key = text_key{declaration.symbol, text_key::part::body};
        for (const auto& candidate : candidates) finder.find(candidate, key, text, inside);
    };
    for (const auto& declaration : program.declarations) visit(visit, declaration);
    for (auto& [function, texts] : plan.that_last_uses) {
        for (auto& [text, uses] : texts) {
            if (const auto* others = plan.last_uses_in(text)) {
                uses.insert(uses.end(), others->begin(), others->end());
            }
        }
    }
}

// Warns where a member `p.m` of a `move` parameter `p` (including `that`) is
// copied because it is not the last use of `p`: when `p.m` is a whole
// initializer, `=` source or returned value in a user-written function (a call
// argument is not reported, since the callee may not copy), outside a loop
// and a compile-time context, and `m` is not known to have a fundamental, pointer or lvalue reference type
// nor read by a later generated initializer.
class member_copy_checker final {
public:
    member_copy_checker(const scope_model& scopes, const initialization_plan& plan,
                        std::vector<diagnostic>& diagnostics)
        : scopes_{scopes}, plan_{plan}, diagnostics_{diagnostics} {}

    auto check(const ir_declaration& function) -> void {
        if (function.kind != declaration_kind::function || function.is_generated ||
            !function.function_statements) {
            return;
        }
        const auto inside = scopes_.inside(function.symbol);
        for (const auto& parameter : function.parameters) {
            if (parameter.passing != passing_style::move || is_this_parameter(parameter)) continue;
            parameter_ = &parameter;
            that_uses_ = parameter.name == "that" ? plan_.that_last_uses_in(function.symbol)
                                                  : nullptr;
            auto* type = parameter.name == "that" ? scopes_.enclosing_type(inside)
                : parameter.type.is_wildcard() ? nullptr
                : scopes_.lookup(parameter.type.text, inside);
            if (type != nullptr) type = scopes_.resolve(*type);
            type_ = type != nullptr && type->kind == scope_model::entry_kind::type ? type
                                                                                   : nullptr;
            // Moving a member in a leading `member = value;` statement that a later
            // generated initializer copies would leave that copy reading a
            // moved-from value.
            generated_reads_ = {};
            sourced_initializers_.clear();
            if (parameter.name == "that") {
                auto list = std::size_t{0};
                for (const auto* initializers :
                     {&function.member_initializers, &function.that_assignments}) {
                    for (auto position = std::size_t{0}; position < initializers->size();
                         ++position) {
                        const auto& initializer = (*initializers)[position];
                        if (initializer.source) {
                            sourced_initializers_[*initializer.source].emplace_back(list,
                                                                                   position);
                        }
                        else if (!initializer.is_base) {
                            generated_reads_[list][initializer.value] = position;
                        }
                    }
                    ++list;
                }
            }
            check(function.function_statements->statements);
        }
    }

private:
    const scope_model& scopes_;
    const initialization_plan& plan_;
    std::vector<diagnostic>& diagnostics_;
    const parameter* parameter_ = nullptr;
    const last_use_map* that_uses_ = nullptr;
    const scope_model::entry* type_ = nullptr;
    // The last position of each value that a generated initializer reads in
    // the member initializers and in the `that` assignments, and the list and
    // position of each initializer that a leading statement replaces.
    std::array<std::map<std::string, std::size_t, std::less<>>, 2> generated_reads_;
    std::unordered_map<statement_id, std::vector<std::pair<std::size_t, std::size_t>>>
        sourced_initializers_;

    // Whether a generated initializer after one that the statement `id`
    // replaces reads `value`.
    [[nodiscard]] auto read_later(statement_id id, const std::string& value) const -> bool {
        const auto found = sourced_initializers_.find(id);
        return found != sourced_initializers_.end() &&
            std::any_of(found->second.begin(), found->second.end(), [&](const auto& at) {
                const auto last = generated_reads_[at.first].find(value);
                return last != generated_reads_[at.first].end() && last->second > at.second;
            });
    }

    // Moving a read in a loop would leave the member moved-from on the next iteration.
    auto check(const statement_list& statements) -> void {
        for (const auto& value : statements) {
            if (value->kind == statement_kind::while_statement ||
                value->kind == statement_kind::do_statement ||
                value->kind == statement_kind::for_statement) {
                continue;
            }
            check(*value);
            for_each_nested_list(*value, [&](const auto& nested) { check(nested); });
        }
    }

    auto check(const statement& value) -> void {
        switch (value.kind) {
        case statement_kind::expression:
        case statement_kind::discard_statement:
            check_text(value, statement_key(value),
                       value.as<statement::expression_form>().text.tree(), false);
            break;
        case statement_kind::return_statement:
            check_text(value, statement_key(value),
                       value.as<statement::expression_form>().text.tree(), true);
            break;
        case statement_kind::declaration_statement: {
            const auto& form = value.as<statement::declaration_form>();
            if (form.declaration && form.declaration->kind == declaration_kind::object &&
                !form.declaration->is_alias && !form.declaration->initializer.empty()) {
                const auto& initializer = form.declaration->initializer;
                check_text(value, statement_key(value, text_key::part::initializer),
                           initializer.tree(), true);
            }
            break;
        }
        case statement_kind::destructuring_statement:
            check_text(value, statement_key(value, text_key::part::initializer),
                       value.as<statement::destructuring_form>().initializer.tree(), true);
            break;
        case statement_kind::block:
        case statement_kind::try_statement:
        case statement_kind::if_statement:
        case statement_kind::while_statement:
        case statement_kind::do_statement:
        case statement_kind::for_statement:
        case statement_kind::break_statement:
        case statement_kind::continue_statement:
        case statement_kind::using_declaration:
        case statement_kind::contract_statement:
        case statement_kind::defer_statement:
        case statement_kind::unsafe_block:
            break;
        }
    }

    auto check_text(const statement& value, const text_key& key, const expression_text& parsed,
                    bool whole_value) -> void {
        const auto* uses = plan_.last_uses_in(key);
        if (that_uses_ != nullptr) {
            if (const auto found = that_uses_->find(key); found != that_uses_->end()) {
                uses = &found->second;
            }
        }
        const auto& tokens = parsed.tokens;
        const auto visit = [&](const auto& self, const expression& node, bool whole,
                               bool compile_time) -> void {
            if (whole && node.kind == expression_kind::member &&
                is_single_name(node.children[0]) && is_single_name(node.children[1]) &&
                tokens[node.first].text == parameter_->name && !compile_time) {
                const auto& member = tokens[node.children[1].first].text;
                const auto last = uses != nullptr && std::any_of(uses->begin(), uses->end(),
                    [&](const last_use& use) {
                        return use.path.size() == 1 && use.path.front() == node.first &&
                            use.name == parameter_->name;
                    });
                if (!last && !copies_cheaply(member) &&
                    !read_later(value.id, "that." + cpp1_identifier(member))) {
                    report(value, parameter_->name + "." + member);
                }
                return;
            }
            for (auto child = std::size_t{0}; child < node.children.size(); ++child) {
                self(self, node.children[child],
                     node.kind == expression_kind::assignment && child == 1 &&
                         tokens[node.op].text == "=",
                     compile_time || compile_time_child(parsed, node, child));
            }
        };
        if (const auto* whole = whole_value ? whole_expression(parsed) : nullptr) {
            visit(visit, *whole, true, false);
        }
        else {
            for (const auto& child : parsed.root.children) visit(visit, child, false, false);
        }
    }

    // Whether the member `name` of the parameter's type has a fundamental, pointer
    // or lvalue reference type, which a move copies.
    [[nodiscard]] auto copies_cheaply(std::string_view name) const -> bool {
        const auto* member = type_ != nullptr ? scopes_.member(*type_, name) : nullptr;
        if (member == nullptr || member->kind != scope_model::entry_kind::object) return false;
        return member->type.kind == type_kind::fundamental || pointer_depth(member->type) > 0 ||
            (member->type.kind == type_kind::reference && !member->type.is_rvalue);
    }

    auto report(const statement& value, const std::string& member) -> void {
        const auto& name = parameter_->name;
        auto message = "'" + member + "' is copied, not moved: only the last use of '" + name +
            "' moves; write '(move " + member + ")' to move it";
        const auto duplicate = std::any_of(diagnostics_.begin(), diagnostics_.end(),
            [&](const diagnostic& issue) {
                return issue.span.begin.line == value.span.begin.line &&
                    issue.span.begin.column == value.span.begin.column &&
                    issue.message == message;
            });
        if (!duplicate) {
            diagnostics_.push_back({"member-copied-not-moved", diagnostic_severity::warning,
                                    value.span, std::move(message)});
        }
    }
};

// Whether a fundamental integer type is signed; nullopt for any other type,
// including `char`, whose signedness is implementation-defined.
auto integer_signedness(const type_id& type) -> std::optional<bool> {
    static const auto signedness = std::unordered_map<std::string_view, bool>{
        {"i8", true}, {"i16", true}, {"i32", true}, {"i64", true}, {"short", true},
        {"int", true}, {"long", true}, {"longlong", true}, {"_schar", true},
        {"signed char", true}, {"long long", true}, {"std::int8_t", true},
        {"std::int16_t", true}, {"std::int32_t", true}, {"std::int64_t", true},
        {"std::ptrdiff_t", true}, {"std::intmax_t", true}, {"std::intptr_t", true},
        {"u8", false}, {"u16", false}, {"u32", false}, {"u64", false}, {"ushort", false},
        {"uint", false}, {"ulong", false}, {"ulonglong", false}, {"_uchar", false},
        {"unsigned", false}, {"unsigned char", false}, {"unsigned short", false},
        {"unsigned int", false}, {"unsigned long", false}, {"unsigned long long", false},
        {"size_t", false}, {"std::size_t", false}, {"std::uint8_t", false},
        {"std::uint16_t", false}, {"std::uint32_t", false}, {"std::uint64_t", false},
        {"std::uintmax_t", false}, {"std::uintptr_t", false},
    };
    const auto* core = &type;
    while (core->kind == type_kind::constant && !core->children.empty()) {
        core = &core->children.front();
    }
    const auto found = signedness.find(core->text);
    if (found == signedness.end()) return std::nullopt;
    return found->second;
}

// safety.md: `<`, `<=`, `>` and `>=` reject signed/unsigned integer operands.
// An operand's signedness is known for an unqualified name declared with an
// integer type and for an integer literal; `cpp2::impl::cmp_*` rejects the rest
// in the Cpp1 compile. With experiment `nonnegative-literal-comparisons`, a
// decimal literal without a `u` suffix compares with either signedness. With
// experiment `newtype`, also `x as T` from one distinct value type to another.
class comparison_checker final {
public:
    comparison_checker(const known_types& types, bool check_signedness,
                       const experiment_set& experiments,
                       const std::map<symbol_id, std::string>& distinct_types,
                       std::vector<diagnostic>& diagnostics)
        : types_{types}, scopes_{types.scopes()}, check_signedness_{check_signedness},
          literals_either_sign_{experiments.enabled("nonnegative-literal-comparisons")},
          distinct_types_{distinct_types}, diagnostics_{diagnostics} {}

    // With `unchecked`, inside an `unsafe` block, as with `-no-comparison-checks`,
    // a mixed-sign comparison is not rejected.
    auto check(const parsed_expression& text, source_span span, scope_point point,
               bool unchecked) -> void {
        const auto saved = std::exchange(check_signedness_, check_signedness_ && !unchecked);
        located_ = &text;
        check(text.tree(), text.tree().root, span, point);
        located_ = nullptr;
        check_signedness_ = saved;
    }

private:
    auto signedness(const expression_text& text, const expression& node, scope_point point) const
        -> std::optional<bool> {
        const auto& value = text.tokens[node.first];
        if (node.kind == expression_kind::literal && node.last == node.first + 1 &&
            value.kind == expression_token_kind::number) {
            const auto& digits = value.text;
            // A floating or user-defined literal is not an integer literal.
            const auto suffix = detail::integer_literal_suffix(digits);
            if (!suffix) return std::nullopt;
            if (suffix->find_first_of("uU") != std::string_view::npos) return false;
            // An unsuffixed decimal literal is signed; a hexadecimal, octal or
            // binary one may be unsigned.
            if (digits.size() > 1 && digits.front() == '0') return std::nullopt;
            if (literals_either_sign_) return std::nullopt;
            return true;
        }
        const auto type = types_.type_of(text, node, point);
        if (!type) return std::nullopt;
        return integer_signedness(unaliased(type->type, scopes_, type->point));
    }

    // `member`: `node` is the name after `x.`.
    auto check(const expression_text& text, const expression& node, source_span span,
               scope_point point, bool member = false) -> void {
        if (node.kind == expression_kind::binary && node.children.size() > 1) {
            auto kinds = std::string{};
            for (auto index = std::size_t{1}; index < node.children.size(); ++index) {
                const auto op = binary_operator(text.tokens, node, index);
                kinds += comparison_kind(op);
                if (check_signedness_ && (kinds.back() == 'l' || kinds.back() == 'g')) {
                    check_signedness(text, node.children[index - 1], node.children[index], op,
                                     span, point);
                }
                if (kinds.back() != '\0') {
                    check_address_comparison(text, node.children[index - 1],
                                             node.children[index], span, point);
                }
            }
            const auto has = [&](char kind) { return kinds.find(kind) != std::string::npos; };
            const auto* message = kinds.size() < 2 ? nullptr
                : has('n') ? "!= comparisons cannot appear in a comparison chain"
                : kinds.find_first_not_of(kinds.front()) != std::string::npos
                ? "a comparison chain must be all < and <=, all > and >=, or all ==" : nullptr;
            if (!has('\0') && message != nullptr) {
                diagnostics_.push_back({"comparison-chain", diagnostic_severity::error,
                    span_of(node.first, span),
                    message});
            }
        }
        // `(xs < ...)` compares the `bool` result of one comparison with the
        // next element, which `cpp2::impl::cmp_*` would reject, but a fold
        // cannot call it.
        if (check_signedness_ && node.kind == expression_kind::fold && !node.children.empty()) {
            const auto left = node.op < node.children.front().first;
            const auto at = left ? node.op + 1 : node.children.front().last;
            auto op = std::string{};
            for (auto index = at; index < (left ? node.children.front().first : node.op); ++index) {
                op += text.tokens[index].text;
            }
            if (const auto kind = comparison_kind(op); kind == 'l' || kind == 'g') {
                diagnostics_.push_back({"comparison-fold", diagnostic_severity::error,
                    span_of(at, span),
                    "a fold over '" + op + "' compares the bool result of one comparison with "
                    "the next element, which is unsafe - fold a test of each element, as "
                    "'(... && (xs " + op + " n))'"});
            }
        }
        if (node.kind == expression_kind::is_as && text.tokens[node.op].text == "as") {
            check_distinct_conversion(text, node, span, point);
            check_type_operand_of_as(text, node.children[0], span, point);
        }
        if (node.kind == expression_kind::is_as && text.tokens[node.op].text == "is") {
            check_type_subject(text, node.children[0], node.children[1], span, point);
        }
        if (node.kind == expression_kind::inspect) {
            for (auto index = std::size_t{2}; index < node.children.size(); ++index) {
                check_type_subject_alternative(text, node.children[0], node.children[index],
                                               span, point);
            }
        }
        if (node.kind == expression_kind::pattern_test) {
            check_type_subject_alternative(text, node.children[0], node.children[1], span, point);
        }
        if (node.kind == expression_kind::name && !member) {
            check_object_template_arguments(text, node, span, point);
        }
        if (node.kind == expression_kind::literal) {
            for (auto index = node.first; index < node.last; ++index) {
                if (text.tokens[index].kind != expression_token_kind::string) continue;
                // A nested literal is located only where it is reported.
                const auto at = path_.empty() ? span_of(index, span) : span;
                const auto nested = interpolated_expressions(text.tokens[index].text);
                for (auto ordinal = std::size_t{0}; ordinal < nested.size(); ++ordinal) {
                    const auto interpolated = parse_expression_text(nested[ordinal]);
                    path_.insert(path_.end(), {index, ordinal});
                    check(interpolated, interpolated.root, at, point);
                    path_.resize(path_.size() - 2);
                }
            }
        }
        for (auto index = std::size_t{0}; index < node.children.size(); ++index) {
            check(text, node.children[index], span, point,
                  node.kind == expression_kind::member && index == 1);
        }
    }

    // The `@newtype`, `@quantity` or `@unit` type that a deduced local
    // initialized with `x as T` or `T(...)` has, or null.
    auto deduced_distinct_type(const scope_entry& local) const -> const scope_entry* {
        const auto* declaring = local.declaring_statement;
        const auto* form = declaring == nullptr
            ? nullptr : std::get_if<statement::declaration_form>(&declaring->form);
        if (form == nullptr || !form->declaration) return nullptr;
        const auto& text = form->declaration->initializer.tree();
        const auto* value = whole_expression(text);
        if (value == nullptr) return nullptr;
        if (value->kind == expression_kind::is_as && value->children.size() == 2 &&
            text.tokens[value->op].text == "as") {
            return distinct_type(text, value->children[1], scopes_.at(*declaring), false);
        }
        return value->kind == expression_kind::call
            ? distinct_type(text, value->children.front(), scopes_.at(*declaring), false)
            : nullptr;
    }

    // The `@newtype`, `@quantity` or `@unit` type that a name, `x` or
    // `lib::x`, declared at `point` has, or that it names, also through an
    // alias, or null.
    auto distinct_type(const expression_text& text, const expression& node, scope_point point,
                       bool declared_type) const -> const scope_entry* {
        if (!point.valid()) return nullptr;
        if (declared_type && !is_name(text, node)) return distinct_value_type(text, node, point);
        auto name = std::string{};
        for (auto index = node.first; index < node.last; ++index) {
            const auto& token = text.tokens[index];
            if (token.kind != expression_token_kind::identifier && token.text != "::") {
                return nullptr;
            }
            name += token.text;
        }
        using kind = scope_model::entry_kind;
        const auto* found = scopes_.lookup(name, point);
        if (found != nullptr) found = scopes_.resolve(*found);
        if (found != nullptr && declared_type) {
            if (found->kind != kind::object && found->kind != kind::parameter &&
                found->kind != kind::statement_parameter) {
                return nullptr;
            }
            if (found->type.is_wildcard()) return deduced_distinct_type(*found);
            found = scopes_.lookup(found->type.text, {found->scope, found->ordinal});
            if (found != nullptr) found = scopes_.resolve(*found);
        }
        // A `@unit` type is itself an alias, of a type not declared here.
        if (const auto* aliased = found != nullptr ? scopes_.aliased(*found) : nullptr) {
            found = aliased;
        }
        return found != nullptr && found->kind == kind::type && distinct_types_.contains(found->symbol)
            ? found : nullptr;
    }

    static auto is_name(const expression_text& text, const expression& node) -> bool {
        return std::all_of(text.tokens.begin() + static_cast<std::ptrdiff_t>(node.first),
                           text.tokens.begin() + static_cast<std::ptrdiff_t>(node.last),
                           [](const expression_token& token) {
            return token.kind == expression_token_kind::identifier || token.text == "::";
        });
    }

    // The distinct type of a value that is not a name: `(a)` or an element
    // `v[i]` of a standard sequence of known type.
    auto distinct_value_type(const expression_text& text, const expression& node,
                             scope_point point) const -> const scope_entry* {
        const auto* value = &node;
        while (value->kind == expression_kind::group && value->children.size() == 1) {
            value = &value->children.front();
        }
        if (value != &node) return distinct_type(text, *value, point, true);
        if (value->kind != expression_kind::subscript || value->children.size() != 2) {
            return nullptr;
        }
        const auto sequence = types_.type_of(text, value->children.front(), point);
        if (!sequence || pointer_depth(sequence->type) != 0) return nullptr;
        const auto& core = sequence->type.core();
        static constexpr auto sequences =
            std::array<std::string_view, 4>{"vector", "array", "deque", "span"};
        if (core.kind != type_kind::name || core.components.size() != 2 ||
            core.components.front().identifier != "std" ||
            std::ranges::find(sequences, core.components.back().identifier) == sequences.end() ||
            core.components.back().arguments.empty()) {
            return nullptr;
        }
        const auto* found = types_.declared_type(
            known_type{core.components.back().arguments.front(), sequence->point});
        if (const auto* aliased = found != nullptr ? scopes_.aliased(*found) : nullptr) {
            found = aliased;
        }
        return found != nullptr && distinct_types_.contains(found->symbol) ? found : nullptr;
    }

    // `T is 0`: a value after `is` whose subject is visibly a type.
    auto check_type_subject(const expression_text& text, const expression& subject,
                            const expression& pattern, source_span span, scope_point point)
        -> void {
        if (!point.valid()) return;
        check_address_comparison(text, subject, pattern, span, point);
        if (pattern.kind == expression_kind::sequence) {
            check_value_after_is(text, pattern, span, point);
            return;
        }
        // `x is (T)`: a parenthesized type is no value.
        if (pattern.kind == expression_kind::group && pattern.children.size() == 1 &&
            is_type_subject(text.tokens, pattern.children.front(), scopes_, point)) {
            auto name = std::string{};
            for (auto index = pattern.children.front().first;
                 index < pattern.children.front().last; ++index) {
                name += text.tokens[index].text;
            }
            diagnostics_.push_back({"type-as-operand", diagnostic_severity::error,
                span_of(pattern.children.front().first, span),
                "'" + name + "' is a type, not a value - to test the type, write 'is " + name +
                "' without parentheses"});
            return;
        }
        if (!is_type_subject(text.tokens, subject, scopes_, point)) return;
        diagnostics_.push_back({"type-subject-value", diagnostic_severity::error,
            span_of(pattern.first, span),
            "'" + text.tokens[subject.first].text + "' is a type, so it cannot be tested "
            "against a value - after 'is', write a type, a template or a concept"});
    }

    // `T as U`: a subject that is visibly a type has no value to convert.
    auto check_type_operand_of_as(const expression_text& text, const expression& subject,
                                  source_span span, scope_point point) -> void {
        if (!point.valid() || !is_type_subject(text.tokens, subject, scopes_, point)) return;
        diagnostics_.push_back({"type-subject-value", diagnostic_severity::error,
            span_of(subject.first, span),
            "'" + text.tokens[subject.first].text + "' is a type, so it has no value to "
            "convert - 'as' converts a value"});
    }

    // `a<b>(c)`: template arguments after a name that names an object, which
    // is no template, where Cpp1 reads `(a < b) > (c)`, unless a base not
    // declared here is searched first or the object holds a generic function
    // expression, whose `operator()` the arguments are for.
    auto check_object_template_arguments(const expression_text& text, const expression& name,
                                         source_span span, scope_point point) -> void {
        if (!point.valid()) return;
        auto spelling = std::string{};
        auto index = name.first;
        for (; index < name.last && text.tokens[index].text != "<"; ++index) {
            const auto& value = text.tokens[index];
            if (value.kind != expression_token_kind::identifier && value.text != "::") return;
            spelling += value.text;
        }
        if (index == name.last || index == name.first) return;
        const auto* found = scopes_.lookup(spelling, point);
        if (found != nullptr) found = scopes_.resolve(*found);
        using kind = scope_model::entry_kind;
        // A base of Cpp1 code may declare a template of the name.
        if (found == nullptr || found->is_template || found->holds_generic_function ||
            (spelling.find("::") == std::string::npos && scopes_.in_unseen_base(spelling, point)) ||
            (found->kind != kind::object && found->kind != kind::parameter &&
             found->kind != kind::statement_parameter)) {
            return;
        }
        diagnostics_.push_back({"object-template-arguments", diagnostic_severity::error,
            span_of(index, span),
            "'" + spelling + "' is a value, not a template, so it takes no template arguments - "
            "'<' after a name begins a template argument list when a '>' closes it"});
    }

    // `x is y`: a name after `is` is a type-id, so one that names an object,
    // a parameter, a value template parameter or a function declared here
    // does not compile.
    auto check_value_after_is(const expression_text& text, const expression& pattern,
                              source_span span, scope_point point) -> void {
        auto name = std::string{};
        for (auto index = pattern.first; index < pattern.last; ++index) {
            const auto& value = text.tokens[index];
            if (value.kind != expression_token_kind::identifier && value.text != "::") return;
            name += value.text;
        }
        const auto* found = scopes_.lookup(name, point);
        if (found != nullptr) found = scopes_.resolve(*found);
        using kind = scope_model::entry_kind;
        if (found == nullptr || (found->kind != kind::object && found->kind != kind::parameter &&
                                 found->kind != kind::statement_parameter &&
                                 found->kind != kind::function &&
                                 (found->kind != kind::template_parameter ||
                                  found->type.empty()))) {
            return;
        }
        // `T: C` with `C` declared elsewhere may be a type that a concept constrains.
        if (found->kind == kind::template_parameter && found->type.kind == type_kind::name &&
            scopes_.lookup(found->type.text, point) == nullptr) {
            return;
        }
        diagnostics_.push_back({"value-after-is", diagnostic_severity::error,
            span_of(pattern.first, span),
            "'" + name + "' is a " + (found->kind == kind::function ? "function" : "value") +
            ", but a name after 'is' is a type - write 'is (" + name + ")' to test against it"});
    }

    // An alternative's patterns, as `check_type_subject`, and its bindings:
    // a type subject has no value to bind or take apart.
    auto check_type_subject_alternative(const expression_text& text, const expression& subject,
                                        const expression& alternative, source_span span,
                                        scope_point point) -> void {
        const auto parts = inspect_alternative_of(text.tokens, alternative);
        for (const auto* pattern : parts.patterns) {
            if (!parts.wildcard) check_type_subject(text, subject, *pattern, span, point);
        }
        const auto* bound = parts.destructuring != nullptr ? parts.destructuring : parts.binding;
        if (bound == nullptr || !point.valid() ||
            !is_type_subject(text.tokens, subject, scopes_, point)) {
            return;
        }
        diagnostics_.push_back({"type-subject-value", diagnostic_severity::error,
            span_of(bound->first, span),
            "'" + text.tokens[subject.first].text + "' is a type, so it has no value to " +
            (bound == parts.binding ? "bind" : "take apart") + " - remove the " +
            (bound == parts.binding ? "'as' binding" : "destructuring")});
    }

    // Whether the underlying type of the distinct type `type` is `other`.
    auto has_underlying(const scope_entry& type, const scope_entry& other) const -> bool {
        const auto* found = scopes_.lookup(distinct_types_.at(type.symbol),
                                           {type.scope, type.ordinal});
        if (found != nullptr) found = scopes_.resolve(*found);
        if (const auto* aliased = found != nullptr ? scopes_.aliased(*found) : nullptr) {
            found = aliased;
        }
        return found != nullptr && found->symbol == other.symbol;
    }

    // `x as T` between two distinct value types: neither converts to the
    // other, unless one is the other's underlying type.
    auto check_distinct_conversion(const expression_text& text, const expression& node,
                                   source_span span, scope_point point) -> void {
        const auto* source = distinct_type(text, node.children[0], point, true);
        const auto* target = distinct_type(text, node.children[1], point, false);
        if (source == nullptr || target == nullptr || source->symbol == target->symbol ||
            has_underlying(*source, *target) || has_underlying(*target, *source)) {
            return;
        }
        diagnostics_.push_back({"newtype-conversion", diagnostic_severity::error, span,
            "no conversion between distinct types " + source->name + " and " + target->name +
            " - convert through the underlying type, as in '(" + spelled(text, node.children[0]) +
            " as " + distinct_types_.find(source->symbol)->second + ") as " +
            spelled(text, node.children[1]) + "'"});
    }

    static auto spelled(const expression_text& text, const expression& node) -> std::string {
        auto result = std::string{};
        const auto word = [](char value) {
            return std::isalnum(static_cast<unsigned char>(value)) != 0 || value == '_';
        };
        for (auto index = node.first; index < node.last; ++index) {
            const auto& token = text.tokens[index].text;
            if (!result.empty() && !token.empty() && word(result.back()) && word(token.front())) {
                result += ' ';
            }
            result += token;
        }
        return result;
    }

    // Whether `node` is a string literal without an interpolation, an array.
    static auto is_array_literal(const expression_text& text, const expression& node) -> bool {
        if (node.kind != expression_kind::literal || node.first == node.last) return false;
        for (auto index = node.first; index < node.last; ++index) {
            const auto& token = text.tokens[index];
            if (token.kind != expression_token_kind::string || token.text.starts_with('$') ||
                !interpolated_expressions(token.text).empty()) {
                return false;
            }
        }
        return true;
    }

    // A pointer compared with a string literal compares addresses.
    auto check_address_comparison(const expression_text& text, const expression& left,
                                  const expression& right, source_span span,
                                  scope_point point) -> void {
        const auto left_literal = is_array_literal(text, left);
        if (left_literal == is_array_literal(text, right)) return;
        const auto& value = left_literal ? right : left;
        const auto type = types_.type_of(text, value, point);
        if (!type) return;
        const auto unaliased_type = unaliased(type->type, scopes_, type->point);
        const auto* pointer = &unaliased_type;
        while (pointer->kind == type_kind::constant && !pointer->children.empty()) {
            pointer = &pointer->children.front();
        }
        if (pointer->kind != type_kind::pointer) return;
        const auto& literal = left_literal ? left : right;
        diagnostics_.push_back({"pointer-string-comparison", diagnostic_severity::error,
            span_of(value.first, span),
            "comparing the pointer '" + spelled(text, value) + "' with a string literal "
            "compares addresses - write 'std::string_view(" + spelled(text, value) + ")' to "
            "compare the text with " + spelled(text, literal)});
    }

    auto check_signedness(const expression_text& text, const expression& left,
                          const expression& right, const std::string& op, source_span span,
                          scope_point point) -> void {
        const auto lhs = signedness(text, left, point);
        const auto rhs = signedness(text, right, point);
        if (!lhs || !rhs || *lhs == *rhs) return;
        const auto* opt_out = op == "<" ? "unchecked_cmp_less" : op == "<=" ? "unchecked_cmp_less_eq"
            : op == ">" ? "unchecked_cmp_greater" : "unchecked_cmp_greater_eq";
        // A signed literal operand, as `0` in `s > 0`, is made unsigned with a `u` suffix.
        const auto& literal = *lhs ? left : right;
        const auto suffix = literal.kind == expression_kind::literal &&
                literal.last == literal.first + 1 &&
                text.tokens[literal.first].kind == expression_token_kind::number
            ? "write '" + text.tokens[literal.first].text + "u' for an unsigned literal, "
            : std::string{};
        diagnostics_.push_back({"mixed-sign-comparison", diagnostic_severity::error,
            span_of(left.first, span),
            "'" + spelled(text, left) + " " + op + " " + spelled(text, right) +
            "' is a mixed signed/unsigned comparison, which is unsafe - " + suffix +
            "use 'as' to change the signedness of one operand, or " + opt_out + " to opt out"});
    }

    const known_types& types_;
    const scope_model& scopes_;
    bool check_signedness_;
    bool literals_either_sign_;
    const std::map<symbol_id, std::string>& distinct_types_;
    std::vector<diagnostic>& diagnostics_;
    // The text being checked, which locates its tokens, and the path from it
    // to the interpolation being checked, as a mention's path.
    const parsed_expression* located_ = nullptr;
    std::vector<std::size_t> path_;

    // Where token `token` of the text or interpolation being checked is.
    auto span_of(std::size_t token, source_span span) const -> source_span {
        if (located_ == nullptr) return span;
        if (path_.empty()) return token_span(*located_, token, span);
        auto path = path_;
        path.push_back(token);
        return interpolated_span(*located_, path).value_or(span);
    }
};

// The `@newtype`, `@quantity` and `@unit` types, which do not convert to each
// other, each with its underlying type.
auto distinct_types_of(const ir_program& program) -> std::map<symbol_id, std::string> {
    auto result = std::map<symbol_id, std::string>{};
    ir_detail::visit_declarations(program.declarations, [&](const ir_declaration& declaration) {
        if (declaration.kind != declaration_kind::type) return;
        for (const auto* metaclass : {"newtype", "quantity", "unit"}) {
            if (const auto* arguments = metaclass_arguments_of(declaration, metaclass)) {
                result.emplace(declaration.symbol,
                               arguments->empty() ? std::string{} : arguments->front());
            }
        }
    });
    return result;
}

// Calls `visit(text, span, point)` with each expression text of
// `declaration`, not of its members: statements, contracts, default
// arguments, a `requires` clause, an alias's value and an expression body
// (a concept's value too), with the statement or declaration that holds it and the scope point it is
// evaluated at. A body in `checked` is not visited, and is added to it.
template<class Visit>
auto visit_declaration_texts(const ir_declaration& declaration, const scope_model& scopes,
                             const Visit& visit, std::set<const function_body*>& checked)
    -> void {
    auto point = scope_point{};
    const auto check = [&](const parsed_expression& text, source_span span) {
        visit(text, span, point);
    };
    const auto check_contract = [&](const contract_clause& clause, source_span span) {
        for (const auto& flag : clause.flags) check(flag, span);
        check(contract_group_text(clause), span);
        check(clause.condition, span);
        check(clause.message, span);
    };
    const auto check_statement = [&](const statement& value) {
        point = scopes.at(value);
        std::visit([&](const auto& form) {
            using form_type = std::remove_cvref_t<decltype(form)>;
            if constexpr (std::is_same_v<form_type, statement::block_form>) {
                for (const auto& parameter : form.parameters) {
                    point = scopes.at(parameter);
                    check(parameter.initializer, value.span);
                }
            }
            else if constexpr (std::is_same_v<form_type, statement::expression_form>) {
                check(form.text, value.span);
            }
            else if constexpr (std::is_same_v<form_type, statement::declaration_form>) {
                // The initializer knows where it begins, unlike the statement's text.
                const auto initialized = form.declaration && !form.declaration->initializer.empty();
                check(initialized ? form.declaration->initializer : form.text, value.span);
            }
            else if constexpr (std::is_same_v<form_type, statement::destructuring_form>) {
                check(form.initializer, value.span);
            }
            else if constexpr (std::is_same_v<form_type, statement::if_form>) {
                check(form.condition, value.span);
            }
            else if constexpr (std::is_same_v<form_type, statement::loop_form>) {
                check(form.condition, value.span);
                check(form.next, value.span);
            }
            else if constexpr (std::is_same_v<form_type, statement::contract_form>) {
                check_contract(form, value.span);
            }
        }, value.form);
    };
    if (!declaration.is_generated) {
        for (const auto& contract : declaration.contracts) {
            point = scopes.inside(declaration.symbol);
            check_contract(contract, declaration.span);
        }
        point = scopes.inside(declaration.symbol);
        for (const auto& parameter : declaration.parameters) {
            check(parameter.default_value, parameter.name_span);
        }
        for (const auto& parameter : declaration.template_parameters) {
            check(parameter.default_value, declaration.span);
        }
        check(declaration.requires_clause, declaration.span);
        if (declaration.kind == declaration_kind::object && !declaration.alias.empty()) {
            check(parsed_expression{declaration.alias, false, false, false,
                                    declaration.alias_begin},
                  declaration.span);
        }
    }
    if (declaration.function_statements) {
        if (checked.insert(declaration.function_statements.get()).second) {
            ir_detail::visit_statements(declaration.function_statements->statements,
                                        check_statement);
        }
    }
    else if (!declaration.is_generated && !declaration.body.empty() &&
             (declaration.kind == declaration_kind::object ||
              declaration.kind == declaration_kind::function ||
              declaration.kind == declaration_kind::concept_declaration)) {
        point = scopes.inside(declaration.symbol);
        check(expression_body_text(declaration.body), declaration.span);
    }
}

// Calls `visit(text, span, point)` with each expression text of `program`, as
// `visit_declaration_texts` does.
template<class Visit>
auto visit_texts(const ir_program& program, const scope_model& scopes, const Visit& visit)
    -> void {
    // A generated member may share its source member's body, which is visited once.
    auto checked = std::set<const function_body*>{};
    ir_detail::visit_declarations(program.declarations, [&](const ir_declaration& declaration) {
        visit_declaration_texts(declaration, scopes, visit, checked);
    });
}

auto check_comparisons(const ir_program& program, const known_types& types,
                       bool check_signedness, const experiment_set& experiments,
                       std::vector<diagnostic>& diagnostics) -> void {
    const auto& scopes = types.scopes();
    const auto distinct_types = experiments.enabled("newtype")
        ? distinct_types_of(program) : std::map<symbol_id, std::string>{};
    auto checker = comparison_checker{types, check_signedness, experiments, distinct_types,
                                      diagnostics};
    // Everything lexically inside an `unsafe` block, function expressions too.
    const auto unsafe_blocks = experiments.enabled("unsafe")
        ? ir_detail::unsafe_spans(program.declarations) : std::vector<source_span>{};
    visit_texts(program, scopes, [&](const parsed_expression& text, source_span span,
                                     scope_point point) {
        checker.check(text, span, point, ir_detail::inside_any(unsafe_blocks, span));
    });
}

// Whether `text` is one string literal with an interpolation, which makes a
// temporary std::string.
auto is_interpolated_literal(const parsed_expression& text) -> bool {
    const auto* node = whole_expression(text.tree());
    if (node == nullptr || node->kind != expression_kind::literal) return false;
    auto interpolates = false;
    for (auto index = node->first; index < node->last; ++index) {
        const auto& tree = text.tree();
        const auto& token = tree.tokens[index];
        if (token.kind != expression_token_kind::string) return false;
        interpolates = interpolates || token.text.starts_with('$') ||
            !interpolated_expressions(token.text).empty();
    }
    return interpolates;
}

// Whether the type `type` names a view, as `std::string_view` or `std::span<T>`.
auto is_view_type(const type_id& type) -> bool {
    const auto* core = &type;
    while (core->kind == type_kind::constant && !core->children.empty()) {
        core = &core->children.front();
    }
    if (core->kind != type_kind::name || core->components.empty()) return false;
    const auto& name = core->components.back().identifier;
    return name.ends_with("string_view") || name == "span";
}

// An interpolation makes a temporary std::string, which a `==` constant cannot
// hold and a view initialized or returned from it outlives.
auto check_interpolation_lifetimes(const ir_program& program,
                                   std::vector<diagnostic>& diagnostics) -> void {
    const auto report = [&](const parsed_expression& text, source_span span, bool constant) {
        if (!is_interpolated_literal(text)) return;
        if (const auto begin = text.position_of(0)) span = {*begin, *begin};
        diagnostics.push_back({"interpolation-lifetime", diagnostic_severity::error, span,
            constant ? "a '==' constant cannot hold a string interpolation '(...)$', which "
                       "makes a std::string at run time - declare it with '='"
                     : "a string interpolation '(...)$' makes a temporary std::string, which "
                       "this view would outlive - use std::string"});
    };
    ir_detail::visit_declarations(program.declarations, [&](const ir_declaration& declaration) {
        if (declaration.is_generated) return;
        if (declaration.kind == declaration_kind::object) {
            if (!declaration.alias.empty()) {
                report(parsed_expression{declaration.alias, false, false, false,
                                         declaration.alias_begin},
                       declaration.span, true);
            }
            else if (is_view_type(declaration.type)) {
                report(declaration.body, declaration.span, false);
            }
            return;
        }
        if (declaration.kind != declaration_kind::function) return;
        const auto view = is_view_type(declaration.type);
        if (!declaration.function_statements) {
            if (view) report(expression_body_text(declaration.body), declaration.span, false);
            return;
        }
        ir_detail::visit_statements(declaration.function_statements->statements,
                                    [&](const statement& value) {
            if (const auto* form = std::get_if<statement::declaration_form>(&value.form);
                form != nullptr && form->declaration) {
                const auto& local = *form->declaration;
                if (local.is_alias && local.kind == declaration_kind::object) {
                    report(local.initializer, value.span, true);
                }
                else if (is_view_type(local.type)) {
                    report(local.initializer, value.span, false);
                }
            }
            const auto* returned = std::get_if<statement::expression_form>(&value.form);
            if (view && returned != nullptr &&
                value.kind == statement_kind::return_statement) {
                report(returned->text, value.span, false);
            }
        });
    });
}

// A `forward` argument forwards a `forward` parameter, so it begins with the
// name of one, as in `forward x` or `forward x.member` (functions.md).
auto check_forward_arguments(const ir_program& program, const scope_model& scopes,
                             std::vector<diagnostic>& diagnostics) -> void {
    visit_texts(program, scopes, [&](const parsed_expression& text, source_span span,
                                     scope_point point) {
        const auto& tree = text.tree();
        const auto walk = [&](const auto& self, const expression& node) -> void {
            if (node.kind == expression_kind::argument &&
                tree.tokens[node.op].text == "forward") {
                const auto first = node.children.front().first;
                const auto& name = tree.tokens[first];
                const auto* entry = name.kind == expression_token_kind::identifier
                    ? scopes.lookup(name.text, point) : nullptr;
                if (entry == nullptr || entry->declared_parameter == nullptr ||
                    entry->declared_parameter->passing != passing_style::forward) {
                    diagnostics.push_back({"forward-argument", diagnostic_severity::error,
                        token_span(text, first, span), "'" + name.text + "' is not a "
                        "'forward' parameter; a 'forward' argument begins with the name of one"});
                }
            }
            for (const auto& child : node.children) self(self, child);
        };
        walk(walk, tree.root);
    });
}

// Whether the operand that ends before token `after` of `text` has its
// address taken, `x&`, rather than being an operand of a binary `&`.
auto address_taken(const expression_text& text, std::size_t after) -> bool {
    const auto find = [&](const auto& self, const expression& node) -> bool {
        if (node.kind == expression_kind::postfix && node.op == after &&
            text.tokens[node.op].text == "&") {
            return true;
        }
        return std::any_of(node.children.begin(), node.children.end(), [&](const expression& child) {
            return child.first <= after && after <= child.last && self(self, child);
        });
    };
    return find(find, text.root);
}

// A constructor initializes its bases and data members in declaration order,
// a member with a default initializer included, after checking its
// preconditions, or, those that name the object, after the bases. A read of a data member that is not yet initialized, as `y`
// or `this.y`, or of a data member of a base declared here that is not yet
// initialized, in a precondition, a leading `member = value;` or
// `Base = value;` statement or a default initializer is
// `use-before-initialization`, and so, in such a statement or initializer,
// are `this` whole and a call of a member function.
auto check_member_reads(const ir_program& program, const scope_model& scopes,
                        std::vector<diagnostic>& diagnostics) -> void {
    auto analyzed = std::set<const function_body*>{};
    ir_detail::visit_declarations(program.declarations, [&](const ir_declaration& type) {
        if (type.kind != declaration_kind::type) return;
        // The data members, and with the bases, in declaration order.
        auto objects = std::vector<const ir_declaration*>{};
        auto bases = std::vector<const ir_declaration*>{};
        // The first data member of each name and of each symbol.
        auto members_by_name = std::unordered_map<std::string_view, const ir_declaration*>{};
        auto members_by_symbol = std::unordered_map<symbol_id, const ir_declaration*>{};
        for (const auto& member : type.members) {
            if (member.kind == declaration_kind::object && member.alias.empty() &&
                !member.is_lazy) {
                objects.push_back(&member);
                if (member.name == "this") {
                    bases.push_back(&member);
                    continue;
                }
                members_by_name.try_emplace(member.name, &member);
                members_by_symbol.try_emplace(member.symbol, &member);
            }
        }
        // The base that `object` declares holds the data member `entry`; a
        // base is named where its type is declared.
        const auto holds = [&](const ir_declaration& object, const scope_entry& entry,
                               scope_point point) {
            const auto* owner = scopes.enclosing_type(point);
            return object.name == "this" && entry.kind == scope_model::entry_kind::object &&
                owner != nullptr &&
                scopes.base_member(object.type, entry.name, {owner->scope, owner->ordinal}) ==
                    &entry;
        };
        auto initialized = std::set<const ir_declaration*>{};
        auto reported = std::set<const ir_declaration*>{};
        // The reads in `text` after its token `from`. Where a member is not
        // yet initialized, which is so in an initializer, `this` whole and a
        // call of a member function, either of which may read it, are too.
        const auto check = [&](const parsed_expression& text, std::size_t from,
                               scope_point point, source_span span, bool in_initializer) {
            if (text.empty()) return;
            for_each_mention(text.tree(), [&](const mention& value) {
                const auto token = value.path.front();
                if (value.compile_time || token < from) return;
                const auto& inner = value.text->tokens;
                const auto through_this = value.name() == "this";
                if (in_initializer && through_this &&
                    (value.token + 1 >= inner.size() ||
                     (inner[value.token + 1].text != "." &&
                      !(inner[value.token + 1].text == "&" &&
                        address_taken(*value.text, value.token + 1))))) {
                    diagnostics.push_back({"use-before-initialization",
                        diagnostic_severity::error, mention_span(text, value, span),
                        "'this' is used before every member was initialized, so a member it "
                        "reads may not be (members are initialized in the order they are "
                        "declared)"});
                    return;
                }
                if (in_initializer && (value.function_name || value.callee_of != nullptr)) {
                    const auto* owner = scopes.enclosing_type(point);
                    const auto* called = named_at(scopes, value.name(), point);
                    if (owner != nullptr && called != nullptr &&
                        called->kind == scope_model::entry_kind::function && called->has_this &&
                        called->scope == owner->inner &&
                        (value.callee_of != nullptr ||
                         (value.token >= 2 && inner[value.token - 2].text == "this"))) {
                        diagnostics.push_back({"use-before-initialization",
                            diagnostic_severity::error, mention_span(text, value, span),
                            "member function " + value.name() + " is called before every "
                            "member was initialized, so a member it reads may not be (members "
                            "are initialized in the order they are declared)"});
                        return;
                    }
                }
                if (value.function_name) return;
                const auto* entry = through_this ? nullptr
                                                 : named_at(scopes, value.name(), point);
                const auto* read = [&]() -> const ir_declaration* {
                    if (through_this) {
                        if (value.token + 2 >= inner.size() || inner[value.token + 1].text != ".") {
                            return nullptr;
                        }
                        const auto found = members_by_name.find(inner[value.token + 2].text);
                        return found == members_by_name.end() ? nullptr : found->second;
                    }
                    if (entry == nullptr) return nullptr;
                    const auto found = members_by_symbol.find(entry->symbol);
                    return found == members_by_symbol.end() ? nullptr : found->second;
                }();
                if (read != nullptr) {
                    if (initialized.contains(read) || !reported.insert(read).second) return;
                    diagnostics.push_back({"use-before-initialization",
                        diagnostic_severity::error, mention_span(text, value, span),
                        "member " + read->name + " is used before it was initialized "
                        "(members are initialized in the order they are declared)"});
                    return;
                }
                if (through_this && value.token + 2 < inner.size() &&
                    inner[value.token + 1].text == ".") {
                    entry = named_at(scopes, inner[value.token + 2].text, point);
                }
                if (entry == nullptr) return;
                for (const auto* base : bases) {
                    if (initialized.contains(base) || !holds(*base, *entry, point)) continue;
                    if (!reported.insert(base).second) return;
                    diagnostics.push_back({"use-before-initialization",
                        diagnostic_severity::error, mention_span(text, value, span),
                        "member " + entry->name + " of base '" + base->type.text + "'" +
                        " is used before the base was initialized (bases and members are "
                        "initialized in the order they are declared)"});
                    return;
                }
            }, &program.function_expressions);
        };
        // A default initializer runs after the members declared before it; a
        // read of its own member is `own-initializer`.
        for (const auto* member : objects) {
            // A base's initializer cannot read the base's own members.
            if (member->name != "this") initialized.insert(member);
            if (!member->function_statements) {
                // A base is no declaration of its own.
                const auto point = scopes.inside(member->symbol);
                check(member->body, 0, point.valid() ? point : scopes.inside(type.symbol),
                      member->span, true);
            }
            initialized.insert(member);
        }
        for (const auto& function : type.members) {
            if (!is_constructor(function)) continue;
            initialized.clear();
            reported.clear();
            if (!function.is_generated) {
                // A precondition that names the object is checked after the bases.
                if (precondition_names_object(function, scopes, scopes.inside(function.symbol))) {
                    initialized.insert(bases.begin(), bases.end());
                }
                for (const auto& contract : function.contracts) {
                    if (contract.is_post || contract.group == "unevaluated") continue;
                    const auto point = scopes.inside(function.symbol);
                    for (const auto& flag : contract.flags) {
                        check(flag, 0, point, function.span, false);
                    }
                    check(contract_group_text(contract), 0, point, function.span, false);
                    check(contract.condition, 0, point, function.span, false);
                    check(contract.message, 0, point, function.span, false);
                }
                initialized.clear();
            }
            if (function.initializer_statements == 0 ||
                !analyzed.insert(function.function_statements.get()).second) {
                continue;
            }
            // The first initializer of each member or base, by name.
            auto initializers = std::unordered_map<std::string_view,
                                                   const ir_declaration::member_initializer*>{};
            auto base_initializers = initializers;
            for (const auto& value : function.member_initializers) {
                initializers.try_emplace(value.member, &value);
                if (value.is_base) base_initializers.try_emplace(value.member, &value);
            }
            const auto first = [](const auto& map, std::string_view name)
                -> const ir_declaration::member_initializer* {
                const auto found = map.find(name);
                return found == map.end() ? nullptr : found->second;
            };
            const auto sources = initializer_sources{function};
            for (const auto* member : objects) {
                const auto* initializer = member->name == "this"
                    ? first(base_initializers, member->type.text)
                    : first(initializers, member->name);
                if (member->name != "this" && !member->base_helper.empty()) {
                    // The earlier of the initializers of the member and of its helper base.
                    const auto* helper = first(initializers, member->base_helper);
                    if (initializer == nullptr ||
                        (helper != nullptr && helper < initializer)) {
                        initializer = helper;
                    }
                }
                const auto* source = initializer == nullptr ? nullptr
                                                            : sources.find(*initializer);
                if (source != nullptr) {
                    const auto& text = source->as<statement::expression_form>().text;
                    const auto& tokens = text.tree().tokens;
                    const auto assigned = static_cast<std::size_t>(
                        std::find_if(tokens.begin(), tokens.end(),
                            [](const auto& token) { return token.text == "="; }) -
                        tokens.begin());
                    check(text, assigned + 1, scopes.at(*source), source->span, true);
                }
                initialized.insert(member);
            }
        }
    });
}

// Namespace-scope objects are initialized in the order they are declared, so
// an initializer that reads one declared later, other than its address
// `x&` or in a function expression's body, is `use-before-initialization`.
auto check_namespace_object_reads(const ir_program& program, const scope_model& scopes,
                                  std::vector<diagnostic>& diagnostics) -> void {
    auto objects = std::vector<const ir_declaration*>{};
    ir_detail::visit_declarations(program.declarations, [&](const ir_declaration& declaration) {
        if (declaration.kind == declaration_kind::object &&
            (declaration.scope == declaration_scope::file ||
             declaration.scope == declaration_scope::namespace_scope) &&
            declaration.alias.empty() && !declaration.is_lazy && !declaration.is_generated &&
            declaration.template_parameters.empty()) {
            objects.push_back(&declaration);
        }
    });
    // The position of the last object that declares each symbol.
    auto last_of = std::unordered_map<symbol_id, std::size_t>{};
    for (auto index = std::size_t{0}; index < objects.size(); ++index) {
        last_of[objects[index]->symbol] = index;
    }
    for (auto reader = objects.begin(); reader != objects.end(); ++reader) {
        const auto& text = (*reader)->body;
        if (text.empty()) continue;
        const auto point = scopes.inside((*reader)->symbol);
        if (!point.valid()) continue;
        auto reported = false;
        // A read of `name`, at `at()`, which ends before token `after` of `in`.
        const auto read = [&](const expression_text& in, const auto& at, std::size_t after,
                              const std::string& name) {
            if (reported || address_taken(in, after)) return;
            const auto* entry = scopes.lookup(name, point);
            if (entry == nullptr) return;
            entry = scopes.resolve(*entry);
            const auto last = last_of.find(entry->symbol);
            if (last == last_of.end() ||
                last->second <= static_cast<std::size_t>(reader - objects.begin())) {
                return;
            }
            reported = true;
            diagnostics.push_back({"use-before-initialization", diagnostic_severity::error, at(),
                "'" + name + "' is used before it was initialized (namespace-scope "
                "objects are initialized in the order they are declared)"});
        };
        for_each_mention(text.tree(), [&](const mention& value) {
            if (value.compile_time || value.function_name) return;
            read(*value.text, [&] { return mention_span(text, value, (*reader)->span); },
                 value.token + 1, value.name());
        }, &program.function_expressions);
        // A qualified name, `N::x`, is no mention, also in a capture. `located`
        // is the text that holds `in`'s tokens, or, with a `path` as a
        // mention's, the interpolation in it that does.
        const auto qualified = [&](const auto& self, const parsed_expression* located,
                                   const std::vector<std::size_t>& path, const expression_text& in,
                                   const expression& node, source_span at) -> void {
            const auto span_of = [&](std::size_t token) {
                if (path.empty()) return token_span(*located, token, at);
                auto inner = path;
                inner.push_back(token);
                return interpolated_span(*located, inner).value_or(at);
            };
            if (node.kind == expression_kind::name) {
                const auto name = name_spelling(in, node);
                if (name.find("::") != name.npos) {
                    read(in, [&] { return span_of(node.first); }, node.last, name);
                }
                else if (const auto* found = is_function_expression_name(name)
                             ? find_function_expression(program.function_expressions, name)
                             : nullptr) {
                    for (const auto& capture : found->captures) {
                        self(self, &capture.expression, {}, capture.expression.tree(),
                             capture.expression.tree().root, at);
                    }
                }
                return;
            }
            if (node.kind == expression_kind::literal) {
                for (auto index = node.first; index < node.last; ++index) {
                    if (in.tokens[index].kind != expression_token_kind::string) continue;
                    const auto nested = interpolated_expressions(in.tokens[index].text);
                    // A nested literal is located only where it is reported.
                    const auto literal = path.empty() ? span_of(index) : at;
                    for (auto ordinal = std::size_t{0}; ordinal < nested.size(); ++ordinal) {
                        const auto parsed = parse_expression_text(nested[ordinal]);
                        auto inner = path;
                        inner.insert(inner.end(), {index, ordinal});
                        self(self, located, inner, parsed, parsed.root, literal);
                    }
                }
                return;
            }
            const auto children = node.kind == expression_kind::member ? std::size_t{1}
                                                                        : node.children.size();
            for (auto index = std::size_t{0}; index < children; ++index) {
                if (!compile_time_child(in, node, index)) {
                    self(self, located, path, in, node.children[index], at);
                }
            }
        };
        qualified(qualified, &text, {}, text.tree(), text.tree().root, (*reader)->span);
    }
}

// A using-declaration names no namespace, and a using-directive and a
// namespace alias name only a namespace, where the name is declared in Cpp2.
auto check_namespace_names(const ir_program& program, const scope_model& scopes,
                           std::vector<diagnostic>& diagnostics) -> void {
    const auto check = [&](const std::string& name, bool alias, source_span span) {
        const auto directive = name.ends_with("::_");
        const auto target = directive ? name.substr(0, name.size() - 3) : name;
        const auto point = scopes.at(span.begin);
        // A using-directive's or namespace alias's name finds only a
        // namespace, so no other declaration hides one.
        const auto* entry = alias || directive ? scopes.lookup_namespace(target, point) : nullptr;
        if (entry == nullptr) entry = scopes.lookup(target, point);
        if (entry == nullptr) return;
        // Namespace aliases that name each other.
        auto seen = std::vector<const scope_model::entry*>{};
        for (const auto* next = entry; next != nullptr && !next->target.empty() &&
             next->kind == scope_model::entry_kind::namespace_node;
             next = scopes.lookup(next->target, {next->scope, next->ordinal})) {
            if (std::find(seen.begin(), seen.end(), next) != seen.end()) {
                diagnostics.push_back({alias ? "invalid-namespace-alias" : "invalid-using-declaration",
                    diagnostic_severity::error, span, "'" + target + "' is a namespace alias that "
                    "names itself through namespace aliases, so it names no namespace"});
                return;
            }
            seen.push_back(next);
        }
        entry = scopes.resolve(*entry);
        const auto is_namespace = entry->kind == scope_model::entry_kind::namespace_node;
        if (alias || directive) {
            if (is_namespace) return;
            diagnostics.push_back({alias ? "invalid-namespace-alias" : "invalid-using-declaration",
                diagnostic_severity::error, span, std::string{alias ? "a namespace alias"
                : "a using-directive"} + " names a namespace, and '" + target + "' is not one"});
        }
        else if (is_namespace) {
            diagnostics.push_back({"invalid-using-declaration", diagnostic_severity::error, span,
                "'" + target + "' is a namespace, which a using-declaration cannot name - write "
                "'using " + target + "::_;' for its names"});
        }
    };
    // 1 for a type, 2 for a function and 4 for an object, through a
    // using-declaration.
    const auto kind_of = [&](const scope_model::entry& value) {
        const auto* resolved = value.kind == scope_model::entry_kind::using_name
            ? scopes.lookup(value.target, {value.scope, value.ordinal}) : &value;
        if (resolved != nullptr) resolved = scopes.resolve(*resolved);
        if (resolved == nullptr) return 0;
        return resolved->kind == scope_model::entry_kind::type ? 1
            : resolved->kind == scope_model::entry_kind::function ? 2
            : resolved->kind == scope_model::entry_kind::object ? 4 : 0;
    };
    // A using-declaration in a namespace or type, of a type where that scope
    // also declares a function or object of its name, or of one of those where
    // it declares a type, directly or by an earlier using-declaration, hides
    // the type as two such declarations do.
    const auto check_hiding = [&](const ir_declaration& declaration) {
        const auto point = scopes.outside(declaration.symbol);
        const auto separator = declaration.using_name.rfind("::");
        const auto name = separator == std::string::npos ? declaration.using_name
                                                         : declaration.using_name.substr(separator + 2);
        const auto entries = scopes.declared(point.scope, name);
        const auto self = std::find_if(entries.begin(), entries.end(), [&](const auto* value) {
            return value->kind == scope_model::entry_kind::using_name &&
                value->span.begin.line == declaration.span.begin.line &&
                value->span.begin.column == declaration.span.begin.column;
        });
        if (self == entries.end()) return;
        const auto kind = kind_of(**self);
        if (kind == 0) return;
        for (const auto* other : entries) {
            if (other == *self || (other->kind == scope_model::entry_kind::using_name &&
                                   scopes.index_of(*other) > scopes.index_of(**self))) {
                continue;
            }
            const auto both = kind | kind_of(*other);
            if ((both & 1) != 0 && (both & 6) != 0) {
                diagnostics.push_back({"type-and-function", diagnostic_severity::error,
                    declaration.span, "'" + name + "' names both a type and " +
                    ((both & 2) != 0 ? "a function" : "an object") +
                    " in one scope, where Cpp1 would hide the type behind it"});
                return;
            }
        }
    };
    // A member template of a dependent base lowers to an alias template,
    // `template<typename... U> using Inner = ...`, which takes only types.
    const auto check_member_template = [&](const ir_declaration& declaration) {
        const auto point = scopes.outside(declaration.symbol);
        if (declaration.scope != declaration_scope::type_scope ||
            declaration.using_name.find('<') == std::string::npos || !scopes.in_template(point)) {
            return;
        }
        const auto* found = scopes.lookup(declaration.using_name, point);
        if (found != nullptr) found = scopes.resolve(*found);
        if (found != nullptr && found->kind == scope_model::entry_kind::type &&
            found->is_template && scopes.has_value_template_parameter(*found)) {
            diagnostics.push_back({"invalid-using-declaration", diagnostic_severity::error,
                declaration.span, "'" + declaration.using_name + "' is a member template of a "
                "dependent base with a value template parameter, which a using-declaration "
                "cannot name - declare an alias template of it instead"});
        }
    };
    const auto check_declaration = [&](const ir_declaration& declaration) {
        if (declaration.kind == declaration_kind::using_declaration) {
            check(declaration.using_name, false, declaration.span);
            if (!declaration.using_name.ends_with("::_")) check_hiding(declaration);
            check_member_template(declaration);
        }
        else if (declaration.kind == declaration_kind::namespace_node &&
                 !declaration.alias.empty()) {
            check(declaration.alias, true, declaration.span);
        }
    };
    ir_detail::visit_declarations(program.declarations, check_declaration,
        [&](const statement& value) {
            if (const auto* form = std::get_if<statement::using_form>(&value.form)) {
                check(form->name, false, value.span);
            }
            else if (const auto* local = std::get_if<statement::declaration_form>(&value.form);
                     local != nullptr && local->declaration &&
                     local->declaration->kind == declaration_kind::namespace_node &&
                     !local->declaration->alias.empty()) {
                check(local->declaration->alias, true, value.span);
            }
        });
}

// Whether the name at `token` of `text` is the operand of a postfix `&`, `x&`.
auto is_address_operand(const expression_text& text, std::size_t token) -> bool {
    const auto find = [&](const auto& self, const expression& node) -> bool {
        if (node.kind == expression_kind::postfix && node.children.size() == 1 &&
            text.tokens[node.op].text == "&" && node.children.front().first == token &&
            node.children.front().last == token + 1) {
            return true;
        }
        return std::ranges::any_of(node.children, [&](const expression& child) {
            return child.first <= token && token < child.last && self(self, child);
        });
    };
    return find(find, text.root);
}

// Rejects an object, object alias, local or statement parameter whose
// initializer uses its own name: the mention finds the declaration being
// initialized. Its address `x&`, also captured as `x&$`, is no use.
auto check_own_initializers(const ir_program& program, const scope_model& scopes,
                            std::vector<diagnostic>& diagnostics) -> void {
    const auto check = [&](const parsed_expression& initializer, const scope_entry* entry,
                           scope_point point, source_span span) {
        if (entry == nullptr || initializer.empty()) return;
        auto reported = false;
        for_each_mention(initializer.tree(), [&](const mention& value) {
            if (reported || value.compile_time || value.function_name ||
                scopes.lookup(value.name(), point) != entry ||
                is_address_operand(*value.text, value.token)) {
                return;
            }
            reported = true;
            diagnostics.push_back({"own-initializer", diagnostic_severity::error,
                mention_span(initializer, value, span),
                "'" + value.name() + "' cannot be used in its own initializer"});
        }, &program.function_expressions);
    };
    ir_detail::visit_declarations(program.declarations, [&](const ir_declaration& declaration) {
        if (declaration.kind != declaration_kind::object || declaration.is_generated ||
            declaration.function_statements) {
            return;
        }
        const auto point = scopes.inside(declaration.symbol);
        const auto* entry = point.valid() ? scopes.lookup(declaration.name, point) : nullptr;
        check(declaration.alias.empty()
                  ? declaration.body
                  : parsed_expression{declaration.alias, false, false, false,
                                      declaration.alias_begin},
              entry, point, declaration.span);
    }, [&](const statement& value) {
        if (const auto* form = std::get_if<statement::declaration_form>(&value.form);
            form != nullptr && form->declaration &&
            form->declaration->kind == declaration_kind::object) {
            check(form->declaration->initializer, scopes.declared_by(value), scopes.at(value),
                  value.span);
        }
        if (const auto* block = std::get_if<statement::block_form>(&value.form)) {
            for (const auto& parameter : block->parameters) {
                check(parameter.initializer, scopes.declared_as(parameter.value),
                      scopes.at(parameter), value.span);
            }
        }
    });
}

// Reports a capture whose expression is no value: a member function of a type
// declared here, `x.f$()` or `f$()` in a member function, or a type, namespace
// or concept declared here. `at` is where the capture is evaluated.
auto check_capture_value(const parsed_expression& captured, scope_point at, source_span span,
                         const scope_model& scopes, const known_types& types,
                         std::vector<diagnostic>& diagnostics) -> bool {
    const auto& tree = captured.tree();
    if (tree.root.children.size() == 1 &&
        tree.root.children.front().kind == expression_kind::member) {
        const auto& member = tree.root.children.front();
        const auto object = types.type_of(tree, member.children[0], at);
        const auto* type = object ? types.declared_type(*object) : nullptr;
        const auto* found = type != nullptr && is_single_name(member.children[1])
            ? scopes.member(*type, tree.tokens[member.children[1].first].text) : nullptr;
        if (found != nullptr && found->kind == scope_model::entry_kind::function) {
            const auto& written = captured.source();
            auto object_text = written.substr(0, written.rfind('.'));
            while (!object_text.empty() && object_text.back() == ' ') object_text.pop_back();
            diagnostics.push_back({"invalid-capture", diagnostic_severity::error,
                token_span(captured, member.first, span),
                "'" + written + "' is a member function, which a '$' capture cannot "
                "copy - capture the object, '" + object_text + "$." + found->name +
                "()', or the result of the call, '" + written + "()$'"});
            return true;
        }
    }
    if (tree.root.children.size() == 1 && is_single_name(tree.root.children.front())) {
        const auto& name = tree.tokens[tree.root.children.front().first].text;
        const auto* found = scopes.lookup(name, at);
        if (found != nullptr) found = scopes.resolve(*found);
        if (found != nullptr && found->kind == scope_model::entry_kind::function &&
            scopes.enclosing_type({found->scope, found->ordinal}) != nullptr &&
            scopes.overload_has_this(*found)) {
            diagnostics.push_back({"invalid-capture", diagnostic_severity::error,
                token_span(captured, 0, span),
                "'" + name + "' is a member function, which a '$' capture cannot copy - "
                "call it, '" + name + "()', or capture the result of the call, '" +
                name + "()$'"});
            return true;
        }
        using enum scope_model::entry_kind;
        if (found != nullptr &&
            (found->kind == type || found->kind == namespace_node ||
             found->kind == concept_declaration)) {
            diagnostics.push_back({"invalid-capture", diagnostic_severity::error,
                token_span(captured, 0, span),
                "'" + name + "' is not a value, which a '$' capture copies - use '" +
                name + "' without '$'"});
            return true;
        }
    }
    return false;
}

// Rejects a capture that names a parameter or local of its own function
// expression, or of a function outside an enclosing function expression,
// neither of which is in scope where the capture is evaluated, and a capture
// of a member function, `x.f$()`, or of a type, namespace or concept declared
// here, none of which is a value.
auto check_capture_scopes(const ir_program& program, const scope_model& scopes,
                          const known_types& types, std::vector<diagnostic>& diagnostics)
    -> void {
    const auto key = [](source_position at) { return std::pair{at.line, at.column}; };
    // A function expression written in another's capture, `(:() = x$;)$`, is
    // evaluated where that capture is.
    auto captured_in = std::unordered_map<std::string_view, const ir_declaration*>{};
    ir_detail::visit_declarations(program.declarations, [&](const ir_declaration& declaration) {
        if (!is_function_expression_name(declaration.name)) return;
        const auto* expression = find_function_expression(program.function_expressions,
                                                          declaration.name);
        if (expression == nullptr) return;
        for (const auto& capture : expression->captures) {
            for (const auto& token : capture.expression.tree().tokens) {
                if (is_function_expression_name(token.text)) captured_in[token.text] = &declaration;
            }
        }
    });
    ir_detail::visit_declarations(program.declarations, [&](const ir_declaration& declaration) {
        const auto inside = scopes.inside(declaration.symbol);
        for (const auto& contract : declaration.contracts) {
            for (const auto& capture : contract.captures) {
                check_capture_value(capture.expression, inside, declaration.span, scopes, types,
                                    diagnostics);
            }
        }
        if (!is_function_expression_name(declaration.name)) return;
        // A postcondition capture taken on entry to each call is evaluated in
        // the function expression, where a local outside it is not in scope.
        for (const auto& contract : declaration.contracts) {
            for (const auto& capture : contract.captures) {
                auto reported = false;
                for_each_mention(capture.expression.tree(), [&](const mention& value) {
                    if (reported || value.function_name || value.compile_time ||
                        std::ranges::any_of(declaration.named_returns,
                            [&](const initialized_parameter& named_return) {
                                return named_return.value.name == value.name();
                            })) {
                        return;
                    }
                    const auto* named = scopes.lookup(value.name(), inside);
                    if (named == nullptr || !scopes.outside_function_expression(*named, inside)) {
                        return;
                    }
                    reported = true;
                    diagnostics.push_back({"invalid-capture", diagnostic_severity::error,
                        mention_span(capture.expression, value, declaration.span),
                        "'" + value.name() + "' is declared outside this function expression, "
                        "but this postcondition capture names its parameter or return value, "
                        "so it is taken on entry to each call, where '" + value.name() +
                        "' is not in scope - capture '" + value.name() + "' on its own, as '" +
                        value.name() + "$'"});
                });
            }
        }
        const auto* expression = find_function_expression(program.function_expressions,
                                                          declaration.name);
        if (expression == nullptr || expression->captures.empty()) return;
        const auto* written_in = &declaration;
        for (auto found = captured_in.find(declaration.name); found != captured_in.end();
             found = captured_in.find(written_in->name)) {
            written_in = found->second;
        }
        const auto outside = scopes.outside(written_in->symbol);
        // The names that a binding in the body's expressions hides where each
        // capture's name `_N` is mentioned: a for-comprehension's, an inspect
        // alternative's or a pattern test's. The texts visited may be temporaries,
        // so the names are copied.
        auto hidden = std::unordered_map<std::string, std::vector<std::string>>{};
        auto checked = std::set<const function_body*>{};
        visit_declaration_texts(declaration, scopes,
            [&](const parsed_expression& text, source_span, scope_point) {
                for_each_mention(text.tree(), [&](const mention& value) {
                    if (value.bound.empty()) return;
                    auto& names = hidden[value.name()];
                    names.insert(names.end(), value.bound.begin(), value.bound.end());
                });
            }, checked);
        for (const auto& capture : expression->captures) {
            if (check_capture_value(capture.expression, outside, declaration.span, scopes, types,
                                    diagnostics)) {
                continue;
            }
            auto reported = false;
            if (const auto found = hidden.find(capture.name); found != hidden.end()) {
                for_each_mention(capture.expression.tree(), [&](const mention& value) {
                    if (reported || value.function_name ||
                        std::ranges::find(found->second, value.name()) == found->second.end() ||
                        scopes.lookup(value.name(), outside) != nullptr) {
                        return;
                    }
                    reported = true;
                    diagnostics.push_back({"capture-own-name", diagnostic_severity::error,
                        mention_span(capture.expression, value, declaration.span),
                        "'" + value.name() + "' is bound in this function expression, but a "
                        "'$' capture is evaluated where the function expression is written - "
                        "use '" + value.name() + "' without '$'"});
                });
            }
            for_each_mention(capture.expression.tree(), [&](const mention& value) {
                if (reported || value.function_name) return;
                const auto span = mention_span(capture.expression, value, declaration.span);
                // Where the capture is evaluated, in another function expression,
                // a local of a function outside that one is not in scope; `this`
                // is, as that function expression captures it.
                if (const auto* named = scopes.lookup(value.name(), outside)) {
                    if (value.compile_time || value.name() == "this" ||
                        !scopes.outside_function_expression(*named, outside)) {
                        return;
                    }
                    reported = true;
                    const auto pack = named->declared_parameter != nullptr &&
                        named->declared_parameter->is_variadic;
                    // `that` cannot be declared again, so the captured
                    // expression is.
                    const auto& written = capture.expression.source();
                    const auto suggestion = pack
                        ? value.name() + "_tuple := std::tuple(" + value.name() + "$...);"
                        : value.name() != "that" ? value.name() + " := " + value.name() + "$;"
                        : "value := " + written + "$;";
                    diagnostics.push_back({"invalid-capture", diagnostic_severity::error, span,
                        "'" + value.name() + "' is declared in a function outside the function "
                        "expression where this '$' capture is evaluated - capture " +
                        (value.name() == "that" ? "the value" : "it") + " there first, as '" +
                        suggestion + "'"});
                    return;
                }
                const auto* entry = scopes.lookup(value.name(),
                    capture.expression.position_of(0) ? scopes.at(span.begin)
                                                      : scopes.inside(declaration.symbol));
                if (entry == nullptr || key(entry->span.begin) < key(declaration.span.begin) ||
                    key(declaration.span.end) < key(entry->span.end)) {
                    return;
                }
                reported = true;
                diagnostics.push_back({"capture-own-name", diagnostic_severity::error, span,
                    "'" + value.name() + "' is declared in this function expression, but a "
                    "'$' capture is evaluated where the function expression is written - "
                    "use '" + value.name() + "' without '$'"});
            });
        }
    });
}

// Rejects an object, parameter or statement parameter whose deduced type,
// `_` or `const _`, would be deduced from a list.
auto check_deduced_lists(const ir_program& program, std::vector<diagnostic>& diagnostics)
    -> void {
    const auto deduced = [](const type_id& type) {
        const auto* core = &type;
        while (core->kind == type_kind::constant && !core->children.empty()) {
            core = &core->children.front();
        }
        return core->is_wildcard();
    };
    const auto check = [&](const type_id& type, const parsed_expression& value,
                           std::string_view name, source_span span, bool alias = false) {
        if (!deduced(type) || value.empty() || !is_returned_list(value)) return;
        const auto named = name.empty() ? std::string{"_"} : std::string{name};
        diagnostics.push_back({"deduced-list", diagnostic_severity::error,
            token_span(value, 0, span),
            "a list '(...)' has no type to deduce the type of '" + named + "' from - declare "
            "its type, as '" + named + ": T " + (alias ? "==" : "=") + " (...)'"});
    };
    ir_detail::visit_declarations(program.declarations,
        [&](const ir_declaration& declaration) {
            if (declaration.is_generated) return;
            if (declaration.kind == declaration_kind::object) {
                if (declaration.alias.empty()) {
                    check(declaration.type, declaration.body, declaration.name,
                          declaration.span);
                }
                else if (deduced(declaration.type)) {
                    check(declaration.type, parsed_expression{declaration.alias},
                          declaration.name, declaration.span, true);
                }
            }
            for (const auto& parameter : declaration.parameters) {
                check(parameter.type, parameter.default_value, parameter.name,
                      parameter.name_span);
            }
        },
        [&](const statement& value) {
            if (const auto* form = std::get_if<statement::declaration_form>(&value.form);
                form != nullptr && form->declaration &&
                form->declaration->kind == declaration_kind::object) {
                const auto& data = *form->declaration;
                check(data.type, data.initializer, data.name, value.span, data.is_alias);
            }
            if (const auto* block = std::get_if<statement::block_form>(&value.form)) {
                for (const auto& parameter : block->parameters) {
                    check(parameter.value.type, parameter.initializer, parameter.value.name,
                          parameter.value.name_span);
                }
            }
        });
}

// Rejects a local without an initializer whose type is visibly a reference,
// which must be bound where it is declared, or that is `static`, which is
// initialized once, where its declaration first runs, and an `out` parameter
// whose type is visibly a reference, which its function cannot bind.
auto check_deferred_references(const ir_program& program, const scope_model& scopes,
                               std::vector<diagnostic>& diagnostics) -> void {
    ir_detail::visit_declarations(program.declarations,
        [&](const ir_declaration& declaration) {
            if (declaration.kind != declaration_kind::function) return;
            for (const auto& parameter : declaration.parameters) {
                if (parameter.passing == passing_style::out &&
                    is_reference_type(parameter.type, scopes,
                                      scopes.inside(declaration.symbol))) {
                    diagnostics.push_back({"uninitialized-reference",
                        diagnostic_severity::error, parameter.type.span,
                        "'out' parameter '" + parameter.name + "' has a reference type, which "
                        "its function cannot bind"});
                }
            }
        },
        [&](const statement& value) {
            const auto* form = std::get_if<statement::declaration_form>(&value.form);
            if (form == nullptr || !form->declaration) return;
            const auto& data = *form->declaration;
            if (data.kind == declaration_kind::object && !data.is_alias &&
                data.initializer.empty() &&
                is_reference_type(data.type, scopes, scopes.at(value))) {
                diagnostics.push_back({"uninitialized-reference", diagnostic_severity::error,
                    value.span, "'" + data.name + "' has a reference type, so it must be "
                    "initialized where it is declared"});
            }
            else if (data.kind == declaration_kind::object && !data.is_alias &&
                     data.initializer.empty() && data.is_static) {
                diagnostics.push_back({"uninitialized-static", diagnostic_severity::error,
                    value.span, "static local '" + data.name + "' must have an initializer, "
                    "since it is initialized once, the first time its declaration runs"});
            }
        });
}

}

auto initialization_plan::constructions_in(statement_id value) const
    -> const std::vector<construction>* {
    const auto found = constructions.find(value);
    return found == constructions.end() ? nullptr : &found->second;
}

auto initialization_plan::last_uses_in(const text_key& text) const
    -> const std::vector<last_use>* {
    const auto found = last_uses.find(text);
    return found == last_uses.end() ? nullptr : &found->second;
}

auto initialization_plan::that_last_uses_in(symbol_id function) const -> const last_use_map* {
    const auto found = that_last_uses.find(function);
    return found == that_last_uses.end() ? nullptr : &found->second;
}

auto analyze_safety(const ir_program& program, bool check_comparisons,
                    const experiment_set& experiments) -> safety_result {
    return analyze_safety(program, scope_model{program}, check_comparisons, experiments);
}

auto analyze_safety(const ir_program& program, const scope_model& scopes,
                    bool check_comparisons, const experiment_set& experiments) -> safety_result {
    auto output = safety_result{};
    auto& diagnostics = output.diagnostics;
    const auto use_after_move = experiments.enabled("use-after-move");
    // The `@linear` types, whose values the flow analysis follows (experiment `linear`).
    auto linear_types = std::set<symbol_id>{};
    // The `that` of each copy constructor.
    auto copied_thats = std::set<const scope_entry*>{};
    ir_detail::visit_declarations(program.declarations, [&](const ir_declaration& declaration) {
        if (experiments.enabled("linear") && declaration.kind == declaration_kind::type &&
            std::find(declaration.metaclasses.begin(), declaration.metaclasses.end(),
                      "linear") != declaration.metaclasses.end()) {
            linear_types.insert(declaration.symbol);
        }
        const auto* that = that_parameter(declaration);
        if (has_receiver(declaration, passing_style::out) && that != nullptr &&
            that->passing == passing_style::in) {
            if (const auto* entry = scopes.declared_as(*that)) copied_thats.insert(entry);
        }
    });
    // The definite last uses come first: the translator moves a linear value there.
    const auto types = known_types{program, scopes};
    const auto callees = known_callees{types};
    find_last_uses(program, scopes, callees, output.plan, experiments, diagnostics);
    output.plan.unchanged_captures = unchanged_capture_lambdas(program, types);
    // A generated member may share its source member's body, which is analyzed once.
    auto analyzed = std::set<const function_body*>{};
    check_own_initializers(program, scopes, diagnostics);
    check_capture_scopes(program, scopes, types, diagnostics);
    check_deferred_references(program, scopes, diagnostics);
    check_deduced_lists(program, diagnostics);
    check_member_reads(program, scopes, diagnostics);
    check_namespace_object_reads(program, scopes, diagnostics);
    check_namespace_names(program, scopes, diagnostics);
    ir_detail::visit_declarations(program.declarations, [&](const ir_declaration& declaration) {
        if (declaration.kind == declaration_kind::object &&
            declaration.scope == declaration_scope::namespace_scope &&
            declaration.alias.empty() && declaration.body.empty()) {
            diagnostics.push_back({
                "uninitialized-namespace-object", diagnostic_severity::error,
                declaration.span, "namespace-scope object must have an initializer"});
        }
        const auto expression_body = declaration.kind == declaration_kind::function &&
            !declaration.function_statements && !declaration.body.empty() &&
            !declaration.is_generated;
        // An expression body returns `-> forward _` by default (functions.md).
        const auto reference = !declaration.is_generated &&
            (declaration.deduction == return_deduction::by_forwarding_ref ||
             declaration.deduction == return_deduction::by_forwarding_typed);
        const auto forwards = reference || (!declaration.is_generated &&
            (declaration.deduction == return_deduction::by_forwarding ||
             (expression_body && return_form_of(declaration) == return_form::implicit_deduced)));
        // A discard `_ = value` returns nothing.
        const auto discards = expression_body &&
            expression_body_text(declaration.body).source() != declaration.body.source();
        if (!reference && !declaration.is_generated && deduces_result_type(declaration)) {
            if (expression_body && !discards && is_returned_list(declaration.body)) {
                diagnostics.push_back({"deduced-return-list", diagnostic_severity::error,
                    token_span(declaration.body, 0, declaration.span),
                    std::string{deduced_list_message}});
            }
            else if (!expression_body && declaration.function_statements) {
                check_deduced_list_returns(declaration.function_statements->statements,
                                           diagnostics);
            }
        }
        if (reference && expression_body && is_returned_list(declaration.body)) {
            diagnostics.push_back({"forward-return-reference", diagnostic_severity::error,
                token_span(declaration.body, 0, declaration.span),
                std::string{forward_temporary_message}});
        }
        else if (forwards && expression_body && !discards &&
                 returns_into_function(declaration.body, declaration, scopes, {}, reference)) {
            if (reference) {
                diagnostics.push_back({"forward-return-reference", diagnostic_severity::error,
                    token_span(declaration.body, 0, declaration.span),
                    std::string{forward_return_message}});
            }
            else {
                output.plan.value_returns.insert({declaration.symbol, text_key::part::body});
            }
        }
        if (expression_body && !discards &&
            returns_owned_address(declaration.body, declaration, scopes, {})) {
            diagnostics.push_back({"owned-address-return", diagnostic_severity::error,
                token_span(declaration.body, 0, declaration.span),
                std::string{owned_address_message}});
        }
        if (!expression_body && (!declaration.function_statements ||
                                 !analyzed.insert(declaration.function_statements.get()).second)) {
            return;
        }
        if (!expression_body) {
            auto referents = parameter_referents{};
            add_parameter_referents(declaration.function_statements->statements, scopes,
                                    referents);
            if (forwards) {
                check_forward_returns(declaration.function_statements->statements, declaration,
                                      scopes, referents, reference, output.plan, diagnostics);
            }
            check_returns(declaration.function_statements->statements, declaration, scopes,
                          referents, diagnostics);
        }

        auto loops = std::vector<loop_frame>{};
        auto defers = std::vector<std::pair<const statement*, int>>{};
        auto reported = std::set<flow_report>{};
        auto assignments = std::set<std::pair<statement_id, std::size_t>>{};
        // A copy constructor's `that`, also where a function expression in it is.
        const auto* that = scopes.lookup("that", scopes.inside(declaration.symbol));
        auto context = analysis_context{diagnostics, output.plan, scopes,
            program.function_expressions, callees, use_after_move,
            experiments.enabled("try-operator"), &loops, &defers, &linear_types, &reported,
            &assignments, nullptr, copied_thats.contains(that) ? that : nullptr,
            declaration.span};
        auto state = analysis_state{};
        for (const auto& parameter : declaration.parameters) {
            // The body initializes an `out` parameter, which `_` cannot name.
            if (parameter.passing == passing_style::out && parameter.name == "_") {
                diagnostics.push_back({"unnamed-out-parameter", diagnostic_severity::error,
                    parameter.name_span, "an 'out' parameter must be named, since the "
                    "function must initialize it"});
            }
            const auto* entry = scopes.declared_as(parameter);
            if (entry != nullptr && !is_this_parameter(parameter) && parameter.name != "_") {
                declare(state, *entry, 0, context);
            }
        }
        check_entry_contracts(declaration, state, context);
        const auto reads = postcondition_reads(declaration, state, context);
        context.postcondition_reads = &reads;
        context.returns_value = returns_value(declaration);
        auto member_initializations = std::set<statement_id>{};
        for (const auto& initializer : declaration.member_initializers) {
            if (initializer.source) member_initializations.insert(*initializer.source);
        }
        context.member_initializations = &member_initializations;
        if (expression_body) {
            analyze_expression_body(declaration, state, context);
            report_uninitialized(state, diagnostics);
            return;
        }
        // The closing brace of the body.
        auto brace = declaration.span.end;
        if (brace.column > 1) --brace.column;
        const auto end = source_span{brace, brace};
        analyze_statements(declaration.function_statements->statements, state, context, 0, &end);
        report_uninitialized(state, diagnostics);
    });
    cppfrontier::check_comparisons(program, types, check_comparisons, experiments, diagnostics);
    check_forward_arguments(program, scopes, diagnostics);
    check_interpolation_lifetimes(program, diagnostics);
    auto copies = member_copy_checker{scopes, output.plan, diagnostics};
    ir_detail::visit_declarations(program.declarations, [&](const ir_declaration& declaration) {
        copies.check(declaration);
    });
    return output;
}

auto check_pointer_safety(const ir_program& program, const scope_model& scopes,
                          const token_list& tokens) -> std::vector<diagnostic> {
    return pointer_checker{program, scopes, tokens}.check();
}

}
