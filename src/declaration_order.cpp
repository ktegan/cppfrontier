#include "declaration_order.hpp"

#include <algorithm>
#include <queue>
#include <tuple>
#include <unordered_map>
#include <utility>

namespace cppfrontier {

namespace {

using node_id = dependency_graph::node_id;
using edge_id = dependency_graph::edge_id;
constexpr auto none = dependency_graph::none;

}

auto dependency_graph::add_node(key value) -> node_id {
    const auto node = keys_.size();
    keys_.push_back(value);
    needs_.emplace_back();
    needed_by_.emplace_back();
    return node;
}

auto dependency_graph::add_edge(node_id from, node_id to, std::optional<binding_need> need, bool soft)
    -> edge_id {
    const auto id = edges_.size();
    edges_.push_back({from, to, need, soft});
    needs_[from].push_back(id);
    needed_by_[to].push_back(id);
    return id;
}

auto dependency_graph::remove_edge(edge_id id) -> void {
    if (edges_[id].removed) return;
    edges_[id].removed = true;
    removed_.push_back(id);
}

auto strongly_connected_components(
    std::size_t node_count, std::span<const node_id> nodes,
    const std::function<std::vector<node_id>(node_id)>& edges_of) -> dependency_components {
    auto result = dependency_components{std::vector<std::size_t>(node_count, none), {}};
    auto order = std::vector<std::size_t>(node_count, none);
    auto low = std::vector<std::size_t>(node_count, none);
    auto on_stack = std::vector<bool>(node_count, false);
    auto stack = std::vector<node_id>{};
    struct frame final {
        node_id node;
        std::vector<node_id> next;
        std::size_t at = 0;
    };
    auto frames = std::vector<frame>{};
    auto count = std::size_t{0};
    const auto enter = [&](node_id node) {
        order[node] = low[node] = count++;
        stack.push_back(node);
        on_stack[node] = true;
        frames.push_back({node, edges_of(node)});
    };
    for (const auto start : nodes) {
        if (order[start] != none) continue;
        enter(start);
        while (!frames.empty()) {
            const auto top = frames.size() - 1;
            const auto node = frames[top].node;
            if (frames[top].at < frames[top].next.size()) {
                const auto other = frames[top].next[frames[top].at++];
                if (order[other] == none) enter(other);
                else if (on_stack[other]) low[node] = std::min(low[node], order[other]);
                continue;
            }
            frames.pop_back();
            if (!frames.empty()) {
                const auto parent = frames.back().node;
                low[parent] = std::min(low[parent], low[node]);
            }
            if (low[node] != order[node]) continue;
            auto& members = result.members.emplace_back();
            for (auto member = none; member != node;) {
                member = stack.back();
                stack.pop_back();
                on_stack[member] = false;
                result.component[member] = result.members.size() - 1;
                members.push_back(member);
            }
        }
    }
    return result;
}

auto break_cycles(dependency_graph& graph, const dependency_split& split)
    -> std::vector<std::vector<edge_id>> {
    auto unbroken = std::vector<std::vector<edge_id>>{};
    // The components left to check; each node's index among the nodes of the
    // one being checked, and that check's generation.
    auto inside = std::vector<std::size_t>(graph.size(), 0);
    auto local = std::vector<std::size_t>(graph.size(), 0);
    auto generation = std::size_t{0};
    auto pending = std::vector<std::vector<node_id>>{};
    auto all = std::vector<node_id>(graph.size());
    for (node_id node = 0; node < all.size(); ++node) all[node] = node;
    pending.push_back(std::move(all));
    while (!pending.empty()) {
        const auto nodes = std::move(pending.back());
        pending.pop_back();
        if (inside.size() < graph.size()) {
            inside.resize(graph.size(), 0);
            local.resize(graph.size(), 0);
        }
        ++generation;
        auto indexes = std::vector<node_id>(nodes.size());
        for (std::size_t index = 0; index < nodes.size(); ++index) {
            inside[nodes[index]] = generation;
            local[nodes[index]] = index;
            indexes[index] = index;
        }
        const auto components = strongly_connected_components(nodes.size(), indexes,
            [&](node_id index) {
                auto next = std::vector<node_id>{};
                for (const auto id : graph.needs(nodes[index])) {
                    const auto& edge = graph.edge_at(id);
                    if (!edge.removed && inside[edge.to] == generation) next.push_back(local[edge.to]);
                }
                return next;
            });
        for (const auto& members : components.members) {
            if (members.size() < 2) continue;
            auto cycle = std::vector<node_id>{};
            cycle.reserve(members.size());
            for (const auto member : members) cycle.push_back(nodes[member]);
            std::ranges::sort(cycle, [&](node_id left, node_id right) {
                return std::pair{graph.key_of(left), left} < std::pair{graph.key_of(right), right};
            });
            const auto removed = graph.removed_edges().size();
            if (split) static_cast<void>(split(graph, cycle));
            if (graph.removed_edges().size() == removed) {
                const auto front = cycle.front();
                const auto in_cycle = [&](node_id node) {
                    return std::ranges::binary_search(cycle, node, [&](node_id left, node_id right) {
                        return std::pair{graph.key_of(left), left} <
                            std::pair{graph.key_of(right), right};
                    });
                };
                // A shortest cycle through `front`, by a search through what
                // it needs back to it.
                auto reached_by = std::unordered_map<node_id, edge_id>{};
                auto queue = std::vector<node_id>{front};
                auto shortest = std::vector<edge_id>{};
                for (std::size_t next = 0; next < queue.size() && shortest.empty(); ++next) {
                    for (const auto id : graph.needs(queue[next])) {
                        const auto to = graph.edge_at(id).to;
                        if (graph.edge_at(id).removed || !in_cycle(to)) continue;
                        if (to == front) {
                            shortest.push_back(id);
                            for (auto at = queue[next]; at != front; at = graph.edge_at(shortest.back()).from) {
                                shortest.push_back(reached_by.at(at));
                            }
                            std::ranges::reverse(shortest);
                            break;
                        }
                        if (reached_by.try_emplace(to, id).second) queue.push_back(to);
                    }
                }
                unbroken.push_back(std::move(shortest));
                auto cut = std::vector<edge_id>{};
                for (const auto id : graph.needs(front)) {
                    if (!graph.edge_at(id).removed && in_cycle(graph.edge_at(id).to)) cut.push_back(id);
                }
                for (const auto id : cut) graph.remove_edge(id);
            }
            pending.push_back(std::move(cycle));
        }
    }
    return unbroken;
}

namespace {

// The node whose key places each node; see `first_need_order`.
auto first_need_places(const dependency_graph& graph, const node_filter& fixed,
                       const node_filter& passing) -> std::vector<node_id> {
    // The nodes, each after every node that needs it.
    auto needed = std::vector<std::size_t>(graph.size(), 0);
    for (edge_id id = 0; id < graph.edge_count(); ++id) {
        if (!graph.edge_at(id).removed) ++needed[graph.edge_at(id).to];
    }
    auto order = std::vector<node_id>{};
    for (node_id node = 0; node < graph.size(); ++node) {
        if (needed[node] == 0) order.push_back(node);
    }
    for (std::size_t index = 0; index < order.size(); ++index) {
        for (const auto id : graph.needs(order[index])) {
            const auto& edge = graph.edge_at(id);
            if (!edge.removed && --needed[edge.to] == 0) order.push_back(edge.to);
        }
    }
    auto placed_by = std::vector<node_id>(graph.size());
    for (node_id node = 0; node < graph.size(); ++node) placed_by[node] = node;
    for (const auto node : order) {
        if (fixed && fixed(node)) continue;
        for (const auto id : graph.needed_by(node)) {
            const auto& edge = graph.edge_at(id);
            if (edge.removed) continue;
            // A passing node is placed by what needs it, not by its own key.
            const auto by = placed_by[edge.from];
            const auto current = placed_by[node];
            if (passing && passing(by)) continue;
            if ((passing && passing(current)) ||
                std::pair{graph.key_of(by), by} < std::pair{graph.key_of(current), current}) {
                placed_by[node] = by;
            }
        }
    }
    return placed_by;
}

}

auto sort_by_first_need(const dependency_graph& graph, const node_filter& fixed,
                        const node_filter& passing) -> first_need_order {
    auto result = first_need_order{{}, first_need_places(graph, fixed, passing)};
    const auto& placed_by = result.placed_by;
    const auto later = [&](node_id left, node_id right) {
        return std::tuple{graph.key_of(placed_by[left]), graph.key_of(left), left} >
            std::tuple{graph.key_of(placed_by[right]), graph.key_of(right), right};
    };
    auto waiting = std::vector<std::size_t>(graph.size(), 0);
    for (edge_id id = 0; id < graph.edge_count(); ++id) {
        if (!graph.edge_at(id).removed) ++waiting[graph.edge_at(id).from];
    }
    auto ready = std::priority_queue<node_id, std::vector<node_id>, decltype(later)>{later};
    auto passed = std::vector<node_id>{};
    const auto take = [&](node_id node) {
        if (passing && passing(node)) passed.push_back(node);
        else ready.push(node);
    };
    const auto emit = [&](node_id first) {
        for (passed.push_back(first); !passed.empty();) {
            const auto node = passed.back();
            passed.pop_back();
            result.nodes.push_back(node);
            for (const auto id : graph.needed_by(node)) {
                const auto& edge = graph.edge_at(id);
                if (!edge.removed && --waiting[edge.from] == 0) take(edge.from);
            }
        }
    };
    for (node_id node = 0; node < graph.size(); ++node) {
        if (waiting[node] == 0) take(node);
    }
    while (!passed.empty()) {
        const auto node = passed.back();
        passed.pop_back();
        emit(node);
    }
    while (!ready.empty()) {
        const auto node = ready.top();
        ready.pop();
        emit(node);
    }
    return result;
}

}
