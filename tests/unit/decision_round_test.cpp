#include <catch2/catch_all.hpp>
#include <cppfrontier/translator.hpp>

#include "../../src/clang/compile.hpp"

#include <algorithm>
#include <string>
#include <string_view>
#include <vector>

namespace {

using namespace cppfrontier;

auto session() -> const clang_session& {
    static const auto value = clang_session{};
    return value;
}

// A Cpp2 program through the decision round, and its final lowering.
struct decided final {
    decided_translation round;
    std::string cpp1;

    explicit decided(const std::string& source, bool with_decisions = true, bool move_only = false) {
        const auto lower = [&](const decisions& unmoved) {
            auto options = translation_options{};
            options.source_path = "decision.cpp2";
            if (move_only) REQUIRE(options.experiments.enable("move-only-to-known-callees"));
            if (with_decisions) options.decided = unmoved;
            auto result = translator{}.translate_source(source, options);
            REQUIRE_FALSE(result.has_errors());
            cpp1 = result.cpp1;
            return lowered_input{.lowered = result.lowered};
        };
        round = compile_decided(session(), "decision.cpp", lower,
                                {.move_only_to_known_callees = move_only});
    }

    [[nodiscard]] auto errors() const -> std::size_t {
        return static_cast<std::size_t>(std::ranges::count(round.compiled.diagnostics, diagnostic_severity::error,
                                                           &diagnostic::severity));
    }
    [[nodiscard]] auto speculative() const -> std::size_t {
        return static_cast<std::size_t>(std::ranges::count(round.sites, true, &decided_site::speculative));
    }
    [[nodiscard]] auto has(std::string_view text) const -> bool { return cpp1.find(text) != std::string::npos; }
};

}

TEST_CASE("a well-formed program is parsed once and moves every last use", "[decision-round]") {
    const auto program = decided{R"(
sink: (copy s: std::string) = std::cout << s;
main: () = {
    s: std::string = "s";
    sink(s);
}
)"};
    CHECK(program.round.rounds == 1);
    CHECK(program.round.decided.empty());
    CHECK(program.errors() == 0);
    CHECK(program.has("sink(CPP2_FORWARD(s))"));
}

TEST_CASE("a last use that a standard function takes by non-const lvalue reference is kept unmoved",
          "[decision-round]") {
    const auto program = decided{R"(
main: () = {
    s: std::string = "old";
    old := std::exchange(s, "new");
    x: std::string = "x";
    y: std::string = "y";
    std::swap(x, y);
    i: int = 8;
    j: int = 9;
    std::cout << std::get<0>(std::tie(i, j)) << old;
    n: int = 4;
    std::cout << std::atomic_ref<int>(n).fetch_add(1);
}
)"};
    INFO(program.cpp1);
    CHECK(program.round.rounds == 2);
    CHECK(program.errors() == 0);
    CHECK(program.round.sites.size() == 6);
    CHECK(program.speculative() == 0);
    CHECK(program.has("std::exchange(s, \"new\")"));
    CHECK(program.has("std::swap(x, y)"));
    CHECK(program.has("std::tie(i, j)"));
    CHECK(program.has("std::atomic_ref<int>(n)"));
}

TEST_CASE("a deleted rvalue overload keeps the last use unmoved", "[decision-round]") {
    const auto program = decided{R"(
show: (r) = std::cout << r.get();
main: () = {
    k: int = 10;
    show(std::ref(k));
}
)"};
    INFO(program.cpp1);
    CHECK(program.round.rounds == 2);
    CHECK(program.errors() == 0);
    CHECK(program.has("std::ref(k)"));
}

TEST_CASE("a UFCS object that a Cpp1 function takes by non-const lvalue reference is kept unmoved",
          "[decision-round]") {
    const auto program = decided{R"(
void twice(int& n, int k) { n *= k; }
struct acc { int total = 0; void add(int& n) { total += n; } };
main: () = {
    b: int = 2;
    b.twice(3);
    a: acc = ();
    n: int = 5;
    a.add(n);
    std::cout << a.total;
}
)"};
    INFO(program.cpp1);
    CHECK(program.round.rounds == 2);
    CHECK(program.errors() == 0);
    CHECK(program.speculative() == 0);
    CHECK(program.round.sites.size() == 2);
}

TEST_CASE("a last use that a constructor takes by non-const lvalue reference in a braced initializer is kept unmoved",
          "[decision-round]") {
    const auto program = decided{R"(
struct two { int* a; int* b; two(int& x, int& y) : a(&x), b(&y) {} };
main: () = {
    a := 1;
    b := 2;
    h: two = (a, b);
    std::cout << h.a*;
}
)"};
    INFO(program.cpp1);
    CHECK(program.round.rounds == 2);
    CHECK(program.errors() == 0);
    CHECK(program.has("two h {a, b}"));
}

TEST_CASE("a last use with an rvalue reference overload stays moved", "[decision-round]") {
    const auto program = decided{R"(
void sink(std::string& s) { std::cout << "lvalue " << s; }
void sink(std::string&& s) { std::cout << "rvalue " << s; }
main: () = {
    t: std::string = "t";
    sink(t);
}
)"};
    CHECK(program.round.rounds == 1);
    CHECK(program.has("sink(CPP2_FORWARD(t))"));
}

TEST_CASE("a user error does not keep a last use unmoved", "[decision-round]") {
    const auto program = decided{R"(
take: (n: int) = std::cout << n;
main: () = {
    s: std::string = "s";
    take(s);
}
)"};
    CHECK(program.round.rounds == 1);
    CHECK(program.errors() > 0);
    CHECK(program.round.decided.empty());
}

TEST_CASE("without the decision round the translator keeps known lvalue reference arguments unmoved",
          "[decision-round]") {
    const auto source = std::string{R"(
void bump(int& n) { ++n; }
main: () = {
    a: int = 1;
    bump(a);
    s: std::string = "old";
    old := std::exchange(s, "new");
    std::cout << old;
}
)"};
    auto options = translation_options{};
    const auto heuristic = translator{}.translate_source(source, options);
    CHECK(heuristic.cpp1.find("bump(a)") != std::string::npos);
    CHECK(heuristic.cpp1.find("std::exchange(s, \"new\")") != std::string::npos);
    options.decided.emplace();
    const auto moved = translator{}.translate_source(source, options);
    CHECK(moved.cpp1.find("bump(cpp2::move(a))") != std::string::npos);
    CHECK(moved.cpp1.find("std::exchange(CPP2_FORWARD(s), \"new\")") != std::string::npos);
    const auto program = decided{source};
    CHECK(program.round.rounds == 2);
    CHECK(program.has("bump(a)"));
}

TEST_CASE("move-only-to-known-callees moves a call argument only where the call as written takes it by value",
          "[decision-round]") {
    const auto source = std::string{R"(
T: type = {
    operator=: (out this) = { }
    operator=: (out this, that) = { }
    operator=: (out this, move that) = { }
    eat: (move this) = { }
    look: (this) = { }
}
void f(T& t, int x) { }
f: (copy t: T, x: double) = { }
g: (copy t: T) = { }
v: (copy t: T) = { }
main: () = {
    a: T = ();
    f(a, 1);
    b: T = ();
    g(b);
    c: T = ();
    c.eat();
    d: T = ();
    d.look();
    e: T = ();
    w: std::vector<T> = ();
    w.push_back(e);
    p: T = ();
    q := (p);
}
)"};
    const auto program = decided{source, true, true};
    INFO(program.cpp1);
    CHECK(program.errors() == 0);
    CHECK(program.speculative() == 0);
    // The Cpp1 `f(T&, int)` takes `a` unmoved, `g` copies, `eat` takes `move this`.
    CHECK(program.has("f(a, 1)"));
    CHECK(program.has("g(cpp2::move(b))"));
    CHECK(program.has("(cpp2::move(c))"));
    // `look` takes `this` as const, and `push_back` its lvalue as `const T&`.
    CHECK(program.has("CPP2_UFCS(look)(d)"));
    CHECK(program.has("(e)"));
    CHECK_FALSE(program.has("cpp2::move(e)"));
    // An initializer is not a call argument.
    CHECK(program.has("cpp2::move(p)"));
    const auto without = decided{source, true, false};
    CHECK(without.has("cpp2::move(e)"));
}
