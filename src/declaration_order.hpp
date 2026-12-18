#pragma once

#include <compare>
#include <coroutine>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <functional>
#include <optional>
#include <span>
#include <string>
#include <utility>
#include <vector>

namespace cppfrontier {

// The pieces of emitted output and what each needs emitted before it. An
// edge `from -> to` means `to` comes before `from`. A node may have a parent:
// a compound node, such as a preprocessor region, whose children are ordered
// among themselves and emitted together where it is. An edge between nodes
// of different compound nodes is taken as an edge between the ancestors of
// its ends that share a parent.
class dependency_graph final {
public:
    using node_id = std::size_t;
    using edge_id = std::size_t;
    static constexpr auto none = static_cast<std::size_t>(-1);

    // Orders the nodes that are ready: the lower key first, then the earlier
    // added.
    struct key final {
        std::uint32_t rank = 0;
        std::uint32_t line = 0;
        std::uint32_t column = 0;
        std::uint32_t kind = 0;
        auto operator<=>(const key&) const = default;
    };

    struct edge final {
        node_id from = none;
        node_id to = none;
        // Why `from` needs `to`, for a diagnostic.
        std::string reason;
        bool removed = false;
    };

    auto add_node(key value, node_id parent = none) -> node_id;
    // `from` needs `to` emitted first.
    auto add_edge(node_id from, node_id to, std::string reason = {}) -> edge_id;
    auto remove_edge(edge_id id) -> void;

    [[nodiscard]] auto size() const -> std::size_t { return keys_.size(); }
    [[nodiscard]] auto key_of(node_id node) const -> const key& { return keys_[node]; }
    [[nodiscard]] auto parent_of(node_id node) const -> node_id { return parents_[node]; }
    // The children of `group`, the nodes without a parent for `none`.
    [[nodiscard]] auto children(node_id group) const -> const std::vector<node_id>& {
        return group == none ? roots_ : children_[group];
    }
    [[nodiscard]] auto edge_count() const -> std::size_t { return edges_.size(); }
    [[nodiscard]] auto edge_at(edge_id id) const -> const edge& { return edges_[id]; }
    // The edges from and to a node, removed ones included.
    [[nodiscard]] auto needs(node_id node) const -> const std::vector<edge_id>& {
        return needs_[node];
    }
    [[nodiscard]] auto needed_by(node_id node) const -> const std::vector<edge_id>& {
        return needed_by_[node];
    }
    // The ends of an edge raised to the ancestors that share a parent, or
    // `none` twice when one end holds the other.
    [[nodiscard]] auto lifted(edge_id id) const -> std::pair<node_id, node_id>;
    // The edges removed so far, in order.
    [[nodiscard]] auto removed_edges() const -> const std::vector<edge_id>& { return removed_; }

private:
    std::vector<key> keys_;
    std::vector<node_id> parents_;
    std::vector<std::size_t> depths_;
    std::vector<std::vector<node_id>> children_;
    std::vector<node_id> roots_;
    std::vector<edge> edges_;
    std::vector<std::vector<edge_id>> needs_;
    std::vector<std::vector<edge_id>> needed_by_;
    std::vector<edge_id> removed_;
};

// Which nodes of a graph are emitted, and how many nodes each still waits
// for through the edges that are not removed, as lifted. A compound node is
// emitted when its children are. It follows edits of the graph at `sync`.
class dependency_schedule final {
public:
    using node_id = dependency_graph::node_id;

    explicit dependency_schedule(const dependency_graph& graph);

    [[nodiscard]] auto ready(node_id node) const -> bool { return waiting_[node] == 0; }
    [[nodiscard]] auto emitted(node_id node) const -> bool { return emitted_[node]; }
    // Marks `node` emitted and calls `became_ready` with each node not yet
    // emitted that then waits for nothing.
    auto emit(node_id node, const std::function<void(node_id)>& became_ready) -> void;
    // Takes in the nodes and edges added and the edges removed since the
    // last call, calling `became_ready` as `emit` does.
    auto sync(const std::function<void(node_id)>& became_ready) -> void;
    // The nodes not yet emitted that `node` needs directly, as lifted.
    [[nodiscard]] auto waiting_for(node_id node) const -> std::vector<node_id>;

private:
    auto add(dependency_graph::edge_id id) -> void;

    const dependency_graph& graph_;
    std::vector<std::size_t> waiting_;
    std::vector<bool> emitted_;
    // Each edge's lifted ends, and whether it still counts as waited for.
    std::vector<std::pair<node_id, node_id>> lifted_;
    std::vector<bool> counted_;
    // The lifted edges that end and that begin at each node.
    std::vector<std::vector<dependency_graph::edge_id>> dependents_;
    std::vector<std::vector<dependency_graph::edge_id>> needs_;
    std::size_t known_edges_ = 0;
    std::size_t known_removed_ = 0;
};

// Visits `root` and, before it, what it needs, depth first and without
// recursion. `enter(node)` is called once for each node that `mark(node)`
// accepts, the first time it is reached, and returns the nodes it needs, or
// nothing when the node is passed over; those are visited in that order, and
// then `leave(node)` is called. A need reached again, as in a cycle, is
// passed over.
template <typename Node, typename Mark, typename Enter, typename Leave>
auto visit_needs_first(Node root, Mark&& mark, Enter&& enter, Leave&& leave) -> void {
    struct frame final {
        Node node;
        std::vector<Node> needs;
        std::size_t next = 0;
    };
    auto frames = std::vector<frame>{};
    const auto start = [&](Node node) {
        if (!mark(node)) return;
        if (std::optional<std::vector<Node>> needs = enter(node)) {
            frames.push_back({node, std::move(*needs)});
        }
    };
    for (start(root); !frames.empty();) {
        if (auto& top = frames.back(); top.next < top.needs.size()) {
            start(top.needs[top.next++]);
            continue;
        }
        auto node = std::move(frames.back().node);
        frames.pop_back();
        leave(node);
    }
}

// A coroutine that computes a `T` and may wait for others of its kind,
// `co_await callee(...)`, nested to any depth: `run_nested` resumes each
// callee and then its caller from one loop, so the nesting is kept on the
// heap rather than the stack. GCC may evaluate a `co_await` in an operand of
// `&&` or `||` that is not evaluated, as in a condition that also holds
// `?:`, so one is written only where it is always evaluated.
template <typename T>
class nested_call final {
public:
    struct promise_type final {
        T value{};
        std::coroutine_handle<promise_type> callee;
        std::exception_ptr error;
        auto get_return_object() -> nested_call {
            return nested_call{std::coroutine_handle<promise_type>::from_promise(*this)};
        }
        auto initial_suspend() noexcept -> std::suspend_always { return {}; }
        auto final_suspend() noexcept -> std::suspend_always { return {}; }
        auto return_value(T result) -> void { value = std::move(result); }
        auto unhandled_exception() -> void { error = std::current_exception(); }
    };
    using handle = std::coroutine_handle<promise_type>;

    struct awaiter final {
        nested_call callee;
        auto await_ready() const noexcept -> bool { return false; }
        auto await_suspend(handle caller) const noexcept -> void {
            caller.promise().callee = callee.handle_;
        }
        // Rethrows what the callee threw.
        auto await_resume() -> T {
            auto& promise = callee.handle_.promise();
            if (promise.error) std::rethrow_exception(promise.error);
            return std::move(promise.value);
        }
    };

    nested_call(nested_call&& other) noexcept : handle_{std::exchange(other.handle_, {})} {}
    nested_call(const nested_call&) = delete;
    auto operator=(const nested_call&) -> nested_call& = delete;
    auto operator=(nested_call&&) -> nested_call& = delete;
    ~nested_call() {
        if (handle_) handle_.destroy();
    }
    auto operator co_await() && -> awaiter { return awaiter{std::move(*this)}; }

    template <typename U>
    friend auto run_nested(nested_call<U> call) -> U;

private:
    explicit nested_call(handle value) : handle_{value} {}
    handle handle_;
};

// Runs `call` and the calls it waits for, and returns its result.
template <typename T>
auto run_nested(nested_call<T> call) -> T {
    using handle = typename nested_call<T>::handle;
    auto running = std::vector<handle>{call.handle_};
    while (!running.empty()) {
        const auto top = running.back();
        top.resume();
        if (auto& promise = top.promise(); !top.done()) {
            running.push_back(std::exchange(promise.callee, {}));
            continue;
        }
        running.pop_back();
    }
    if (call.handle_.promise().error) std::rethrow_exception(call.handle_.promise().error);
    return std::move(call.handle_.promise().value);
}

// The strongly connected components of `nodes` through the edges among
// them that `follows(from, to)` accepts, found without recursion: the
// component of each node, `none` for the others, and the members of each,
// in the order the search completes them, so each component needs only
// earlier ones.
struct dependency_components final {
    std::vector<std::size_t> component;
    std::vector<std::vector<dependency_graph::node_id>> members;
};
[[nodiscard]] auto strongly_connected_components(
    std::size_t node_count, std::span<const dependency_graph::node_id> nodes,
    const std::function<std::vector<dependency_graph::node_id>(dependency_graph::node_id)>& edges_of)
    -> dependency_components;

// The edges of a shortest cycle through `node` among `nodes`, through the
// lifted edges not removed whose ends are both in `nodes`; empty when none.
[[nodiscard]] auto shortest_cycle(const dependency_graph& graph,
                                  std::span<const dependency_graph::node_id> nodes,
                                  dependency_graph::node_id node)
    -> std::vector<dependency_graph::edge_id>;

// Called when the sort finds the nodes of `cycle`, children of one parent,
// waiting for each other and for nothing else not yet emitted. It may split
// a node, adding nodes and edges and removing edges, and returns whether it
// changed the graph.
using dependency_split = std::function<bool(dependency_graph& graph,
                                            std::span<const dependency_graph::node_id> cycle)>;

struct dependency_order final {
    // Each node once, a compound node right before its children.
    std::vector<dependency_graph::node_id> nodes;
    // For each cycle that no split broke, the edges of a shortest cycle
    // through its first node, which was then emitted before what it needs.
    std::vector<std::vector<dependency_graph::edge_id>> cycles;
};

// Removes edges until no node needs itself through others: each cycle, as
// the nodes of a strongly connected component, lowest key first, is given to
// `split`, which removes edges among them; when it removes none, the edges
// from the first of them to the others are removed. Returns, for each cycle
// no split broke, the edges of a shortest cycle through its first node.
auto break_cycles(dependency_graph& graph, const dependency_split& split)
    -> std::vector<std::vector<dependency_graph::edge_id>>;

// The order of the nodes of a graph without cycles in which each follows what
// it needs and otherwise comes as early as the first node that needs it,
// directly or through others: of the ready nodes, the one taken first is the
// one whose lowest key, among its own and those of the nodes that need it, is
// lowest, then the one of lowest own key. A node that `fixed` accepts keeps
// its own key. A node that `passing` accepts places no node and is taken
// as soon as it is ready, so that it orders the nodes that need it as edges
// to what it needs would. With each node, the node whose key placed it,
// itself or one that needs it.
struct first_need_order final {
    std::vector<dependency_graph::node_id> nodes;
    std::vector<dependency_graph::node_id> placed_by;
};
using node_filter = std::function<bool(dependency_graph::node_id)>;
[[nodiscard]] auto first_need_places(const dependency_graph& graph, const node_filter& fixed,
                                     const node_filter& passing = {})
    -> std::vector<dependency_graph::node_id>;
[[nodiscard]] auto sort_by_first_need(const dependency_graph& graph, const node_filter& fixed,
                                      const node_filter& passing = {})
    -> first_need_order;

// Kahn's algorithm: emits the ready node of lowest key, so the order of keys
// is kept wherever the edges allow it. When nodes remain and none is ready,
// `split` is offered the cycle of the first key that needs no other cycle.
[[nodiscard]] auto sort_dependencies(dependency_graph& graph, const dependency_split& split = {})
    -> dependency_order;

}
