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

auto dependency_graph::add_node(key value, node_id parent) -> node_id {
    const auto node = keys_.size();
    keys_.push_back(value);
    parents_.push_back(parent);
    depths_.push_back(parent == none ? 0 : depths_[parent] + 1);
    children_.emplace_back();
    needs_.emplace_back();
    needed_by_.emplace_back();
    (parent == none ? roots_ : children_[parent]).push_back(node);
    return node;
}

auto dependency_graph::add_edge(node_id from, node_id to, std::string reason) -> edge_id {
    const auto id = edges_.size();
    edges_.push_back({from, to, std::move(reason)});
    needs_[from].push_back(id);
    needed_by_[to].push_back(id);
    return id;
}

auto dependency_graph::remove_edge(edge_id id) -> void {
    if (edges_[id].removed) return;
    edges_[id].removed = true;
    removed_.push_back(id);
}

auto dependency_graph::lifted(edge_id id) const -> std::pair<node_id, node_id> {
    auto from = edges_[id].from;
    auto to = edges_[id].to;
    while (depths_[from] > depths_[to]) from = parents_[from];
    while (depths_[to] > depths_[from]) to = parents_[to];
    if (from == to) return {none, none};
    while (parents_[from] != parents_[to]) {
        from = parents_[from];
        to = parents_[to];
    }
    return {from, to};
}

dependency_schedule::dependency_schedule(const dependency_graph& graph) : graph_{graph} {
    sync([](node_id) {});
}

auto dependency_schedule::add(edge_id id) -> void {
    const auto [from, to] = graph_.lifted(id);
    lifted_.push_back({from, to});
    counted_.push_back(false);
    if (from == none || graph_.edge_at(id).removed || emitted_[from] || emitted_[to]) return;
    counted_[id] = true;
    ++waiting_[from];
    dependents_[to].push_back(id);
    needs_[from].push_back(id);
}

auto dependency_schedule::emit(node_id node, const std::function<void(node_id)>& became_ready)
    -> void {
    emitted_[node] = true;
    for (const auto id : dependents_[node]) {
        if (!counted_[id]) continue;
        counted_[id] = false;
        const auto from = lifted_[id].first;
        if (--waiting_[from] == 0 && !emitted_[from]) became_ready(from);
    }
}

auto dependency_schedule::sync(const std::function<void(node_id)>& became_ready) -> void {
    const auto known_nodes = waiting_.size();
    waiting_.resize(graph_.size());
    emitted_.resize(graph_.size());
    dependents_.resize(graph_.size());
    needs_.resize(graph_.size());
    for (; known_edges_ < graph_.edge_count(); ++known_edges_) add(known_edges_);
    for (; known_removed_ < graph_.removed_edges().size(); ++known_removed_) {
        const auto id = graph_.removed_edges()[known_removed_];
        if (!counted_[id]) continue;
        counted_[id] = false;
        const auto from = lifted_[id].first;
        if (--waiting_[from] == 0 && !emitted_[from]) became_ready(from);
    }
    for (auto node = known_nodes; node < graph_.size(); ++node) {
        if (waiting_[node] == 0) became_ready(node);
    }
}

auto dependency_schedule::waiting_for(node_id node) const -> std::vector<node_id> {
    auto result = std::vector<node_id>{};
    for (const auto id : needs_[node]) {
        if (counted_[id]) result.push_back(lifted_[id].second);
    }
    return result;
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

auto shortest_cycle(const dependency_graph& graph, std::span<const node_id> nodes, node_id node)
    -> std::vector<edge_id> {
    auto inside = std::vector<bool>(graph.size(), false);
    for (const auto member : nodes) inside[member] = true;
    auto edges = std::unordered_map<node_id, std::vector<edge_id>>{};
    for (edge_id id = 0; id < graph.edge_count(); ++id) {
        if (graph.edge_at(id).removed) continue;
        const auto [from, to] = graph.lifted(id);
        if (from != none && inside[from] && inside[to]) edges[from].push_back(id);
    }
    // A search from `node` through what it needs, back to it.
    auto reached_by = std::unordered_map<node_id, edge_id>{};
    auto pending = std::queue<node_id>{};
    pending.push(node);
    while (!pending.empty()) {
        const auto current = pending.front();
        pending.pop();
        for (const auto id : edges[current]) {
            const auto next = graph.lifted(id).second;
            if (next == node) {
                auto result = std::vector<edge_id>{id};
                for (auto at = current; at != node;) {
                    const auto back = reached_by.at(at);
                    result.push_back(back);
                    at = graph.lifted(back).first;
                }
                std::ranges::reverse(result);
                return result;
            }
            if (reached_by.try_emplace(next, id).second) pending.push(next);
        }
    }
    return {};
}

auto sort_dependencies(dependency_graph& graph, const dependency_split& split) -> dependency_order {
    auto result = dependency_order{};
    auto schedule = dependency_schedule{graph};
    const auto later = [&](node_id left, node_id right) {
        return std::pair{graph.key_of(left), left} > std::pair{graph.key_of(right), right};
    };
    using ready_queue = std::priority_queue<node_id, std::vector<node_id>, decltype(later)>;
    struct frame final {
        node_id group;
        ready_queue ready;
    };
    auto frames = std::vector<frame>{};
    // The frame of each compound node being emitted, by node; the file's is `none`'s.
    auto open = std::unordered_map<node_id, std::size_t>{};
    auto started = std::vector<bool>(graph.size(), false);
    auto forced = std::vector<bool>(graph.size(), false);
    const auto push_ready = [&](node_id node) {
        if (const auto found = open.find(graph.parent_of(node)); found != open.end()) {
            frames[found->second].ready.push(node);
        }
    };
    const auto enter = [&](node_id group) {
        open.emplace(group, frames.size());
        frames.push_back({group, ready_queue{later}});
        for (const auto child : graph.children(group)) {
            if (schedule.ready(child)) frames.back().ready.push(child);
        }
    };
    enter(none);
    while (!frames.empty()) {
        auto& top = frames.back();
        if (!top.ready.empty()) {
            const auto node = top.ready.top();
            top.ready.pop();
            if (started[node] || (!schedule.ready(node) && !forced[node])) continue;
            started[node] = true;
            result.nodes.push_back(node);
            if (graph.children(node).empty()) schedule.emit(node, push_ready);
            else enter(node);
            continue;
        }
        auto remaining = std::vector<node_id>{};
        for (const auto child : graph.children(top.group)) {
            if (!started[child]) remaining.push_back(child);
        }
        if (remaining.empty()) {
            const auto group = top.group;
            open.erase(group);
            frames.pop_back();
            if (group != none) schedule.emit(group, push_ready);
            continue;
        }
        // Each waits for another: the first cycle that needs no other.
        auto inside = std::vector<bool>(graph.size(), false);
        for (const auto node : remaining) inside[node] = true;
        const auto components = strongly_connected_components(graph.size(), remaining,
            [&](node_id node) {
                auto next = schedule.waiting_for(node);
                std::erase_if(next, [&](node_id other) { return !inside[other]; });
                return next;
            });
        auto chosen = std::span<const node_id>{};
        auto first = none;
        for (const auto& members : components.members) {
            const auto needs_other = std::ranges::any_of(members, [&](node_id node) {
                return std::ranges::any_of(schedule.waiting_for(node), [&](node_id other) {
                    return inside[other] && components.component[other] != components.component[node];
                });
            });
            if (needs_other) continue;
            const auto earliest = *std::ranges::min_element(members, [&](node_id left, node_id right) {
                return std::pair{graph.key_of(left), left} < std::pair{graph.key_of(right), right};
            });
            if (first == none || later(first, earliest)) {
                first = earliest;
                chosen = members;
            }
        }
        auto cycle = std::vector<node_id>(chosen.begin(), chosen.end());
        std::ranges::sort(cycle, [&](node_id left, node_id right) { return later(right, left); });
        const auto size = graph.size();
        const auto edges = graph.edge_count();
        const auto removed = graph.removed_edges().size();
        if (split && split(graph, cycle) &&
            (graph.size() != size || graph.edge_count() != edges ||
             graph.removed_edges().size() != removed)) {
            started.resize(graph.size());
            forced.resize(graph.size());
            schedule.sync(push_ready);
            continue;
        }
        result.cycles.push_back(shortest_cycle(graph, cycle, first));
        forced[first] = true;
        frames.back().ready.push(first);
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
