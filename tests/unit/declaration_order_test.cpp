#include <catch2/catch_all.hpp>

#include <algorithm>
#include <optional>
#include <stdexcept>
#include <utility>
#include <vector>

#include "../../src/declaration_order.hpp"
#include "test_support.hpp"

namespace {

using namespace cppfrontier;
using node_id = dependency_graph::node_id;

auto at(std::uint32_t line) -> dependency_graph::key { return {0, line, 1, 0}; }

}

TEST_CASE("the sort keeps the order of keys that the edges allow", "[declaration_order]") {
    auto graph = dependency_graph{};
    const auto a = graph.add_node(at(1));
    const auto b = graph.add_node(at(2));
    const auto c = graph.add_node(at(3));
    const auto d = graph.add_node(at(4));
    graph.add_edge(c, d);  // c needs d
    graph.add_edge(b, a);  // already satisfied by the keys
    const auto order = sort_dependencies(graph);
    CHECK(order.nodes == std::vector<node_id>{a, b, d, c});
    CHECK(order.cycles.empty());
}

TEST_CASE("a lower rank comes first", "[declaration_order]") {
    auto graph = dependency_graph{};
    const auto late = graph.add_node({1, 1, 1, 0});
    const auto early = graph.add_node({0, 9, 1, 0});
    CHECK(sort_dependencies(graph).nodes == std::vector<node_id>{early, late});
}

TEST_CASE("the children of a compound node stay together", "[declaration_order]") {
    auto graph = dependency_graph{};
    const auto before = graph.add_node(at(1));
    const auto region = graph.add_node(at(2));
    const auto first = graph.add_node(at(3), region);
    const auto second = graph.add_node(at(4), region);
    const auto after = graph.add_node(at(5));
    graph.add_edge(first, second);
    // An edge into the region from outside waits for the whole region.
    graph.add_edge(before, first);
    const auto order = sort_dependencies(graph);
    CHECK(order.nodes == std::vector<node_id>{region, second, first, before, after});
    CHECK(order.cycles.empty());
}

TEST_CASE("a split breaks a cycle", "[declaration_order]") {
    auto graph = dependency_graph{};
    const auto a = graph.add_node(at(1));
    const auto b = graph.add_node(at(2));
    const auto a_needs_b = graph.add_edge(a, b, "a holds b");
    graph.add_edge(b, a, "b's body calls a");
    auto offered = std::vector<node_id>{};
    // Moves b's needing part into a node after a.
    const auto split = [&](dependency_graph& value, std::span<const node_id> cycle) {
        offered.assign(cycle.begin(), cycle.end());
        if (value.size() != 2) return false;
        static_cast<void>(a_needs_b);
        const auto body = value.add_node(at(2));
        value.remove_edge(1);
        value.add_edge(body, a, "b's body calls a");
        value.add_edge(body, b);
        return true;
    };
    const auto order = sort_dependencies(graph, split);
    CHECK(offered == std::vector<node_id>{a, b});
    CHECK(order.nodes == std::vector<node_id>{b, a, 2});
    CHECK(order.cycles.empty());
}

TEST_CASE("a cycle no split breaks is reported through its first node", "[declaration_order]") {
    auto graph = dependency_graph{};
    const auto a = graph.add_node(at(1));
    const auto b = graph.add_node(at(2));
    const auto c = graph.add_node(at(3));
    const auto d = graph.add_node(at(4));
    graph.add_edge(a, c, "a needs c");
    graph.add_edge(c, b, "c needs b");
    graph.add_edge(b, a, "b needs a");
    graph.add_edge(c, a, "c needs a");
    graph.add_edge(d, a);
    const auto order = sort_dependencies(graph);
    REQUIRE(order.cycles.size() == 1);
    // The shortest cycle through a: a -> c -> a.
    const auto& cycle = order.cycles.front();
    REQUIRE(cycle.size() == 2);
    CHECK(graph.edge_at(cycle[0]).reason == "a needs c");
    CHECK(graph.edge_at(cycle[1]).reason == "c needs a");
    CHECK(order.nodes == std::vector<node_id>{a, b, c, d});
}

TEST_CASE("only a cycle that needs no other is offered", "[declaration_order]") {
    auto graph = dependency_graph{};
    // a and b wait for each other and for the later cycle c, d.
    const auto a = graph.add_node(at(1));
    const auto b = graph.add_node(at(2));
    const auto c = graph.add_node(at(3));
    const auto d = graph.add_node(at(4));
    graph.add_edge(a, b);
    graph.add_edge(b, a);
    graph.add_edge(a, c);
    graph.add_edge(c, d);
    graph.add_edge(d, c);
    const auto order = sort_dependencies(graph);
    REQUIRE(order.cycles.size() == 2);
    CHECK(graph.edge_at(order.cycles[0].front()).from == c);
    CHECK(order.nodes == std::vector<node_id>{c, d, a, b});
}

TEST_CASE("a schedule follows emitted nodes and edits", "[declaration_order]") {
    auto graph = dependency_graph{};
    const auto a = graph.add_node(at(1));
    const auto b = graph.add_node(at(2));
    const auto c = graph.add_node(at(3));
    graph.add_edge(a, b);
    const auto edge = graph.add_edge(a, c);
    auto schedule = dependency_schedule{graph};
    CHECK_FALSE(schedule.ready(a));
    CHECK(schedule.waiting_for(a) == std::vector<node_id>{b, c});
    auto ready = std::vector<node_id>{};
    const auto note = [&](node_id node) { ready.push_back(node); };
    schedule.emit(b, note);
    CHECK(ready.empty());
    graph.remove_edge(edge);
    schedule.sync(note);
    CHECK(ready == std::vector<node_id>{a});
    const auto d = graph.add_node(at(4));
    graph.add_edge(d, c);
    schedule.sync(note);
    CHECK_FALSE(schedule.ready(d));
    schedule.emit(c, note);
    CHECK(ready == std::vector<node_id>{a, d});
}

TEST_CASE("strongly connected components complete what they need first", "[declaration_order]") {
    // 0 <-> 1 needs 2 <-> 3; 4 alone.
    const auto edges = std::vector<std::vector<node_id>>{{1}, {0, 2}, {3}, {2}, {}};
    const auto nodes = std::vector<node_id>{0, 1, 2, 3, 4};
    const auto found = strongly_connected_components(5, nodes,
        [&](node_id node) { return edges[node]; });
    REQUIRE(found.members.size() == 3);
    CHECK(found.component[2] == found.component[3]);
    CHECK(found.component[0] == found.component[1]);
    CHECK(found.component[2] < found.component[0]);
}

TEST_CASE("the sort takes linear time without recursion", "[declaration_order][scaling]") {
    // A chain each of whose links needs the next, in reverse source order.
    const auto run = [](std::size_t count) {
        auto graph = dependency_graph{};
        for (std::size_t index = 0; index < count; ++index) {
            graph.add_node(at(static_cast<std::uint32_t>(index)));
            if (index > 0) graph.add_edge(index - 1, index);
        }
        return [graph = std::move(graph), count] {
            auto sorted = graph;
            const auto order = sort_dependencies(sorted);
            CHECK(order.nodes.size() == count);
            CHECK(order.nodes.front() == count - 1);
        };
    };
    const auto [small, large] = test_support::least_seconds(run(50000), run(200000));
    UNSCOPED_INFO(small << " s, " << large << " s");
    CHECK(large / small < 8);
    // One long cycle: an iterative component search.
    auto graph = dependency_graph{};
    constexpr auto count = std::size_t{100000};
    for (std::size_t index = 0; index < count; ++index) {
        graph.add_node(at(static_cast<std::uint32_t>(index)));
    }
    for (std::size_t index = 0; index < count; ++index) graph.add_edge(index, (index + 1) % count);
    const auto order = sort_dependencies(graph);
    CHECK(order.nodes.size() == count);
    REQUIRE(order.cycles.size() == 1);
    CHECK(order.cycles.front().size() == count);
}

TEST_CASE("break_cycles offers each cycle to a split, else cuts its first node and returns the cycle", "[declaration_order]") {
    auto graph = dependency_graph{};
    const auto a = graph.add_node(at(1));
    const auto b = graph.add_node(at(2));
    const auto c = graph.add_node(at(3));
    const auto d = graph.add_node(at(4));
    graph.add_edge(a, b);
    const auto b_needs_a = graph.add_edge(b, a);
    const auto c_needs_d = graph.add_edge(c, d);
    const auto d_needs_c = graph.add_edge(d, c);
    auto offered = std::vector<std::vector<node_id>>{};
    const auto unbroken = break_cycles(graph, [&](dependency_graph& value, std::span<const node_id> cycle) {
        offered.emplace_back(cycle.begin(), cycle.end());
        if (cycle.front() != a) return false;
        value.remove_edge(b_needs_a);
        return true;
    });
    CHECK(offered.size() == 2);
    // The cycle of c and d is returned, from c.
    CHECK(unbroken == std::vector<std::vector<dependency_graph::edge_id>>{{c_needs_d, d_needs_c}});
    // a and b lost b's edge; c, which no split broke, lost its own.
    auto removed = std::vector<std::pair<node_id, node_id>>{};
    for (const auto id : graph.removed_edges()) {
        removed.emplace_back(graph.edge_at(id).from, graph.edge_at(id).to);
    }
    std::ranges::sort(removed);
    CHECK(removed == std::vector<std::pair<node_id, node_id>>{{b, a}, {c, d}});
}

TEST_CASE("a node comes as early as the first node that needs it", "[declaration_order]") {
    auto graph = dependency_graph{};
    const auto user = graph.add_node(at(1));
    const auto run = graph.add_node(at(2));
    const auto used = graph.add_node(at(3));
    const auto helper = graph.add_node(at(4));
    const auto fixed_late = graph.add_node(at(5));
    graph.add_edge(user, used);
    graph.add_edge(used, helper);
    graph.add_edge(run, fixed_late);
    const auto order = sort_by_first_need(graph, [&](node_id node) { return node == fixed_late; });
    // `used` and the `helper` it needs move up to `user`; `fixed_late` keeps
    // its key, so `run` waits for it.
    CHECK(order.nodes == std::vector<node_id>{helper, used, user, fixed_late, run});
    CHECK(order.placed_by[helper] == user);
    CHECK(order.placed_by[fixed_late] == fixed_late);
}

TEST_CASE("a passing node orders the nodes that need it as edges to what it needs would",
          "[declaration_order]") {
    // `user` needs `a` and `b` through `set`, whose own key places nothing:
    // `b` moves up to `user`, before `other`.
    auto graph = dependency_graph{};
    const auto a = graph.add_node(at(1));
    const auto user = graph.add_node(at(2));
    const auto other = graph.add_node(at(3));
    const auto b = graph.add_node(at(4));
    const auto last = graph.add_node(at(5));
    const auto set = graph.add_node(at(0));
    graph.add_edge(user, set);
    graph.add_edge(set, a);
    graph.add_edge(set, b);
    graph.add_edge(last, user);
    graph.add_edge(last, other);
    const auto order = sort_by_first_need(graph, {}, [&](node_id node) { return node == set; });
    CHECK(order.nodes == std::vector<node_id>{a, b, set, user, other, last});
    CHECK(order.placed_by[b] == user);
    CHECK(order.placed_by[set] == user);
}

TEST_CASE("breaking cycles and the first-need sort take linear time", "[declaration_order][scaling]") {
    // A chain in reverse source order, each link in a cycle with its own pair.
    const auto run = [](std::size_t count) {
        auto graph = dependency_graph{};
        for (std::size_t index = 0; index < 2 * count; ++index) {
            graph.add_node(at(static_cast<std::uint32_t>(index)));
        }
        for (std::size_t index = 0; index < count; ++index) {
            graph.add_edge(2 * index, 2 * index + 1);
            graph.add_edge(2 * index + 1, 2 * index);
            if (index > 0) graph.add_edge(2 * (index - 1), 2 * index);
        }
        return [graph = std::move(graph), count] {
            auto broken = graph;
            break_cycles(broken, {});
            const auto order = sort_by_first_need(broken, {});
            CHECK(order.nodes.size() == 2 * count);
        };
    };
    const auto [small, large] = test_support::least_seconds(run(25000), run(100000));
    UNSCOPED_INFO(small << " s, " << large << " s");
    CHECK(large / small < 8);
}

TEST_CASE("a depth-first visit places each node after what it needs", "[declaration_order]") {
    // 0 needs 2 and 1, 1 needs 3, 3 needs 0 (a cycle), 2 is passed over.
    const auto needs = std::vector<std::vector<int>>{{2, 1}, {3}, {}, {0}};
    auto seen = std::vector<char>(needs.size(), 0);
    auto order = std::vector<int>{};
    visit_needs_first(0, [&](int node) { return std::exchange(seen[node], char{1}) == 0; },
        [&](int node) -> std::optional<std::vector<int>> {
            if (node == 2) return std::nullopt;
            return needs[node];
        },
        [&](int node) { order.push_back(node); });
    CHECK(order == std::vector<int>{3, 1, 0});
}

TEST_CASE("a depth-first visit and nested calls do not recurse", "[declaration_order]") {
    constexpr auto depth = 200000;
    auto seen = std::vector<char>(depth, 0);
    auto order = std::vector<int>{};
    visit_needs_first(0, [&](int node) { return std::exchange(seen[node], char{1}) == 0; },
        [&](int node) {
            return std::optional{node + 1 < depth ? std::vector<int>{node + 1} : std::vector<int>{}};
        },
        [&](int node) { order.push_back(node); });
    REQUIRE(order.size() == std::size_t{depth});
    CHECK(order.front() == depth - 1);
    CHECK(order.back() == 0);
    const auto count = [](const auto& self, int left) -> nested_call<int> {
        if (left == 0) co_return 0;
        co_return 1 + co_await self(self, left - 1);
    };
    CHECK(run_nested(count(count, depth)) == depth);
}

TEST_CASE("a nested call rethrows what its callee throws", "[declaration_order]") {
    const auto fail = [](const auto& self, int left) -> nested_call<int> {
        if (left == 0) throw std::runtime_error{"deep"};
        co_return co_await self(self, left - 1);
    };
    CHECK_THROWS_AS(run_nested(fail(fail, 1000)), std::runtime_error);
}
