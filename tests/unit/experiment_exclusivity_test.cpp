#include <catch2/catch_all.hpp>
#include <cppfrontier/translator.hpp>

#include "../../src/check/runner.hpp"
#include "../../src/clang/binder.hpp"
#include "../../src/scope_model.hpp"
#include "../support/fake_facts.hpp"

#include <algorithm>
#include <initializer_list>
#include <string>
#include <string_view>
#include <vector>

namespace {

auto session() -> const cppfrontier::clang_session& {
    static const auto value = cppfrontier::clang_session{};
    return value;
}

// The translation of `source` with the typed checks run on Clang's facts of it.
auto translate(const std::string& source, bool enabled = true,
               std::initializer_list<std::string_view> also = {}) -> cppfrontier::translation_result {
    auto options = cppfrontier::translation_options{};
    options.source_path = "exclusivity.cpp2";
    if (enabled) REQUIRE(options.experiments.enable("exclusivity"));
    for (const auto name : also) REQUIRE(options.experiments.enable(name));
    auto result = cppfrontier::translator{}.translate_source(source, options);
    for (const auto& issue : result.diagnostics) {
        UNSCOPED_INFO(issue.span.begin.line << ":" << issue.span.begin.column << ": " << issue.message);
    }
    // Clang checks only a translation without errors.
    if (result.has_errors()) return result;
    const auto bound = cppfrontier::bind_translation(session(), result.lowered, "exclusivity.cpp");
    REQUIRE(bound.facts != nullptr);
    for (const auto& issue : bound.unit.diagnostics()) {
        UNSCOPED_INFO("clang " << issue.line << ":" << issue.column << ": " << issue.message);
    }
    CHECK(bound.unit.error_count() == 0);
    const auto scopes = cppfrontier::scope_model{result.program};
    auto typed = std::vector<cppfrontier::diagnostic>{};
    cppfrontier::run_checks(cppfrontier::check_phase::typed,
                            {result.program, scopes, result.tokens, result.options, bound.facts.get()}, typed);
    std::ranges::stable_sort(typed, [](const auto& a, const auto& b) { return a.span.begin < b.span.begin; });
    for (const auto& issue : typed) {
        UNSCOPED_INFO(issue.span.begin.line << ":" << issue.span.begin.column << ": " << issue.message);
    }
    result.diagnostics.insert(result.diagnostics.end(), typed.begin(), typed.end());
    return result;
}

// A program that the typed checks read with the facts a test gives.
struct with_facts final {
    cppfrontier::translation_result result;
    cppfrontier::test::fake_facts known;

    explicit with_facts(const std::string& source) {
        auto options = cppfrontier::translation_options{};
        REQUIRE(options.experiments.enable("exclusivity"));
        result = cppfrontier::translator{}.translate_source(source, options);
        REQUIRE_FALSE(result.has_errors());
    }

    // The node of kind `kind` at `line`:`column`.
    [[nodiscard]] auto node(std::uint32_t line, std::uint32_t column, cppfrontier::node_kind kind) const
        -> cppfrontier::cpp2_ref {
        for (const auto& range : result.lowered.main.map) {
            const auto& value = range.node;
            if (value.kind == kind && value.span.begin.line == line && value.span.begin.column == column) {
                return value;
            }
        }
        FAIL("no node at " << line << ":" << column);
        return {};
    }

    // A callee declared in the file, taking its parameters as `parameters`.
    [[nodiscard]] auto callee(const std::vector<cppfrontier::passing>& parameters) -> cppfrontier::callee_info {
        auto value = cppfrontier::callee_info{};
        const auto number = known.add_type({.cpp1 = "int"});
        for (const auto how : parameters) value.parameters.push_back({.how = how, .type = number});
        value.cpp2_declaration = node(1, 1, cppfrontier::node_kind::declaration);
        value.function = known.add_decl({.qualified_name = "add", .cpp2 = value.cpp2_declaration});
        return value;
    }

    [[nodiscard]] auto check() const -> std::vector<cppfrontier::diagnostic> {
        const auto scopes = cppfrontier::scope_model{result.program};
        auto found = std::vector<cppfrontier::diagnostic>{};
        cppfrontier::run_checks(cppfrontier::check_phase::typed,
                                {result.program, scopes, result.tokens, result.options, &known}, found);
        return found;
    }
};

auto violations(const cppfrontier::translation_result& result)
    -> std::vector<cppfrontier::diagnostic> {
    auto found = std::vector<cppfrontier::diagnostic>{};
    for (const auto& issue : result.diagnostics) {
        if (issue.code == "exclusivity-violation") found.push_back(issue);
    }
    return found;
}

auto at(const cppfrontier::translation_result& result, std::uint32_t line, std::uint32_t column)
    -> bool {
    return std::any_of(result.diagnostics.begin(), result.diagnostics.end(),
        [&](const auto& issue) {
            return issue.code == "exclusivity-violation" && issue.span.begin.line == line &&
                issue.span.begin.column == column;
        });
}

constexpr auto callees = std::string_view{
    "two: (inout a: int, inout b: int) = { a += b; }\n"
    "add: (inout a: int, b: int) = { a += b; }\n"
    "set: (out a: int, b: int) = { a = b; }\n"
    "size: (v: std::vector<int>) -> int = v.ssize();\n"};

}

TEST_CASE("an object passed inout cannot be used by another argument", "[experiments][exclusivity]") {
    const auto result = translate(std::string{callees} +
        "P: @struct type = { x: int = 0; y: int = 0; }\n"
        "main: () = {\n"
        "    x := 1;\n"
        "    two(x, x);\n"
        "    add(x, x);\n"
        "    add(x, x + 1);\n"
        "    p: P = ();\n"
        "    add(p.x, p.y);\n"
        "    y: int;\n"
        "    set(out y, x);\n"
        "    set(out y, y);\n"
        "    add(x, (x));\n"
        "}\n");
    const auto found = violations(result);
    REQUIRE(found.size() == 5);
    CHECK(at(result, 8, 12));
    CHECK(at(result, 9, 12));
    CHECK(at(result, 10, 12));
    // Distinct parts of an object are disjoint.
    CHECK_FALSE(at(result, 12, 14));
    CHECK(at(result, 15, 16));
    CHECK(at(result, 16, 13));
    CHECK(found.front().message ==
          "'x' is passed inout and also used by another argument of the same call - copy what the other argument reads into a local before the call");
    CHECK(found[3].message ==
          "'y' is passed out and also used by another argument of the same call - copy what the other argument reads into a local before the call");
}

TEST_CASE("the argument read while another is inout is reported", "[experiments][exclusivity]") {
    const auto result = translate(std::string{callees} +
        "main: () = {\n"
        "    x := 1;\n"
        "    add(x, x);\n"
        "    v: std::vector<int> = (1, 2);\n"
        "    add(v[0], size(v));\n"
        "    add(x,\n"
        "        x * 2);\n"
        "}\n");
    const auto found = violations(result);
    REQUIRE(found.size() == 3);
    CHECK(found[0].span.begin.line == 7);
    CHECK(found[0].span.begin.column == 12);
    CHECK(found[1].span.begin.line == 9);
    CHECK(found[1].span.begin.column == 20);
    CHECK(found[2].span.begin.line == 11);
    CHECK(found[2].span.begin.column == 9);
}

TEST_CASE("a container and its element passed to one call, either of them inout, conflict", "[experiments][exclusivity]") {
    const auto result = translate(
        "f: (in v: std::vector<int>, inout e: int) = { e = v.ssize(); }\n"
        "g: (inout v: std::vector<int>, in e: int) = { v.push_back(e); }\n"
        "h: (inout v: std::vector<int>, inout e: int) = { v.push_back(e); e = 1; }\n"
        "k: (in e: int, inout v: std::vector<int>) = { v.push_back(e); }\n"
        "main: () = {\n"
        "    items: std::vector<int> = (1, 2, 3);\n"
        "    f(items, items[0]);\n"
        "    g(items, items[0]);\n"
        "    h(items, items[0]);\n"
        "    k(items[0], items);\n"
        "    items.g(items[1]);\n"
        "}\n");
    const auto found = violations(result);
    REQUIRE(found.size() == 5);
    for (std::uint32_t line = 7; line <= 11; ++line) {
        INFO(line);
        CHECK(std::ranges::any_of(found, [&](const auto& issue) { return issue.span.begin.line == line; }));
    }
}

TEST_CASE("a call's result that refers into an operand is within that operand", "[experiments][exclusivity]") {
    const auto result = translate(
        "f: (in v: std::vector<int>, inout e: int) = { e = v.ssize(); }\n"
        "first: (inout v: std::vector<int>) -> forward int = v[0];\n"
        "pointed: (in p: *std::vector<int>) -> forward int = p*[0];\n"
        "fp: (in p: *std::vector<int>, inout e: int) = { e = p*.ssize(); }\n"
        "main: () = {\n"
        "    items: std::vector<int> = (1, 2, 3);\n"
        "    other: std::vector<int> = (4);\n"
        "    f(items, items.front());\n"
        "    f(items, first(items));\n"
        "    f(other, items.front());\n"
        "    p := items&;\n"
        "    fp(p, pointed(p));\n"
        "}\n");
    // The result of `pointed(p)` is in what `p` points to, not in `p`.
    const auto found = violations(result);
    REQUIRE(found.size() == 2);
    CHECK(found[0].span.begin.line == 8);
    CHECK(found[1].span.begin.line == 9);
    // The message names the element expression passed, and the operand it refers into.
    CHECK(found[0].message ==
          "'items.front()', which refers into 'items', is passed inout and also used by another argument of the same call - copy what the other argument reads into a local before the call");
}

TEST_CASE("a call's result that may refer into several operands is within each of them", "[experiments][exclusivity]") {
    const auto result = translate(
        "f: (in v: std::vector<int>, inout e: int) = { e = v.ssize(); }\n"
        "pick: (inout a: std::vector<int>, inout b: std::vector<int>, left: bool) -> forward int = {\n"
        "    if left { return a[0]; }\n"
        "    return b[0];\n"
        "}\n"
        "main: () = {\n"
        "    items: std::vector<int> = (1, 2, 3);\n"
        "    other: std::vector<int> = (4);\n"
        "    third: std::vector<int> = (5);\n"
        "    f(other, pick(items, other, true));\n"
        "    f(third, pick(items, other, true));\n"
        "    _ = items.ssize() + other.ssize();\n"
        "}\n");
    const auto found = violations(result);
    REQUIRE(found.size() == 1);
    CHECK(found[0].span.begin.line == 10);
    CHECK(found[0].message == "'pick(items, other, true)', which refers into 'items' or 'other', is passed inout and also "
                              "used by another argument of the same call - copy what the other argument reads into a local before the call");
}

TEST_CASE("a call's result only assumed to refer into an operand makes a warning", "[experiments][exclusivity]") {
    const auto result = translate(
        "int& slot(std::vector<int>& v);\n"
        "take: (inout a: int, b: std::vector<int>) = { a = b.ssize(); }\n"
        "main: () = {\n"
        "    v: std::vector<int> = (1, 2, 3);\n"
        "    take(slot(v), v);\n"
        "}\n");
    const auto found = violations(result);
    REQUIRE(found.size() == 1);
    CHECK(found[0].severity == cppfrontier::diagnostic_severity::warning);
    CHECK(found[0].message.find("; a call's result is only assumed to refer into it: no body of the function") !=
          std::string::npos);
}

TEST_CASE("a call's result that refers into what a raw pointer operand points to is within its pointee",
          "[experiments][exclusivity]") {
    const auto result = translate(
        "inline int& first(std::vector<int>* p) { return (*p)[0]; }\n"
        "f: (in v: std::vector<int>, inout e: int) = { e = v.ssize(); }\n"
        "fp: (in p: *std::vector<int>, inout e: int) = { e = p*.ssize(); }\n"
        "pointed: (in p: *std::vector<int>) -> forward int = p*[0];\n"
        "main: () = {\n"
        "    items: std::vector<int> = (1, 2, 3);\n"
        "    p := items&;\n"
        "    f(p*, first(p));\n"
        "    fp(p, first(p));\n"
        "    f(p*, pointed(p));\n"
        "}\n");
    // `fp` takes the pointer, which does not overlap what it points to.
    const auto found = violations(result);
    REQUIRE(found.size() == 2);
    CHECK(found[0].span.begin.line == 8);
    CHECK(found[1].span.begin.line == 10);
    CHECK(found[0].message == "'first(p)', which refers into 'p*', is passed inout and also used by another argument of the same call - copy what the other argument reads into a local before the call");
}

TEST_CASE("a call in a capture is checked where its function expression appears",
          "[experiments][exclusivity][hunt]") {
    const auto result = translate(std::string{callees} +
        "inc: (inout a: int, b: int) -> int = { a += b; return a; }\n"
        "main: () = {\n"
        "    x := 1;\n"
        "    l := :() -> int = { return (inc(x, x))$; };\n"
        "    _ = l();\n"
        "}\n");
    const auto found = violations(result);
    REQUIRE(found.size() == 1);
    CHECK(at(result, 8, 40));
}

TEST_CASE("a function expression's capture is an object of its own",
          "[experiments][exclusivity][hunt]") {
    const auto result = translate(std::string{callees} +
        "P: @struct type = { x: int = 0; y: int = 0; }\n"
        "main: () = {\n"
        "    k := 1;\n"
        "    j := 2;\n"
        "    p: P = ();\n"
        "    a := :() = two(k$, k$);\n"
        "    b := :() = { add(k$, k$ * 2); };\n"
        "    c := :() = { two(k$, j$); add(k$, j$); two(p$.x, p$.y); };\n"
        "    d := :() = two(p$.x, p$.x);\n"
        "    _ = a; _ = b; _ = c; _ = d;\n"
        "}\n");
    const auto found = violations(result);
    REQUIRE(found.size() == 3);
    CHECK(at(result, 10, 24));
    CHECK(at(result, 11, 26));
    CHECK(at(result, 13, 26));
    CHECK(found.front().message ==
          "'k$' is passed inout and also used by another argument of the same call - copy what the other argument reads into a local before the call");
    CHECK(found.back().message ==
          "'p$.x' is passed inout and also used by another argument of the same call - copy what the other argument reads into a local before the call");
}

TEST_CASE("distinct objects, in parameters and unknown callees are not reported",
          "[experiments][exclusivity]") {
    const auto result = translate(std::string{callees} +
        "read: (a: int, b: int) -> int = a + b;\n"
        "P: @struct type = { x: int = 0; y: int = 0; }\n"
        "main: () = {\n"
        "    a := 1;\n"
        "    b := 2;\n"
        "    two(a, b);\n"
        "    add(a, b);\n"
        "    add(a, read(b, b));\n"
        "    _ = read(a, a);\n"
        "    unknown(a, a);\n"
        "    std::swap(a, a);\n"
        "    p: P = ();\n"
        "    q: P = ();\n"
        "    add(p.x, q.x);\n"
        "    c: int;\n"
        "    set(out c, a);\n"
        "    add(a, 1);\n"
        "}\n");
    for (const auto& issue : result.diagnostics) INFO(issue.code << ": " << issue.message);
    CHECK(violations(result).empty());
}

TEST_CASE("an inout receiver is the first argument of its call", "[experiments][exclusivity]") {
    const auto result = translate(std::string{callees} +
        "T: type = {\n"
        "    public m: int = 0;\n"
        "    public n: int = 0;\n"
        "    bump: (inout this, k: int) = { m += k; }\n"
        "    peek: (this, k: int) -> int = m + k;\n"
        "    run: (inout this) = {\n"
        "        bump(m);\n"
        "        bump(this.n);\n"
        "        this.bump(peek(1));\n"
        "        add(m, n);\n"
        "        add(m, this.m);\n"
        "        two(m, m);\n"
        "        _ = peek(m);\n"
        "    }\n"
        "}\n"
        "main: () = {\n"
        "    t: T = ();\n"
        "    t.bump(t.m);\n"
        "    t.bump(t.peek(0));\n"
        "    u: T = ();\n"
        "    t.bump(u.m);\n"
        "    x: int = 1;\n"
        "    x.add(x);\n"
        "    x.add(1);\n"
        "    y := x;\n"
        "    y.add(y);\n"
        "    _ = t.peek(t.m) + y;\n"
        "    v: std::vector<int> = (1);\n"
        "    v.push_back(v[0]);\n"
        "}\n");
    const auto found = violations(result);
    for (const auto& issue : found) INFO(issue.span.begin.line << ":" << issue.span.begin.column);
    REQUIRE(found.size() == 9);
    CHECK(at(result, 11, 14));
    CHECK(at(result, 12, 14));
    CHECK(at(result, 13, 19));
    CHECK(at(result, 15, 16));
    CHECK(at(result, 16, 16));
    CHECK(at(result, 22, 12));
    CHECK(at(result, 23, 12));
    CHECK(at(result, 27, 11));
    CHECK(at(result, 30, 11));
    CHECK(found.front().message ==
          "'this' is passed inout and also used by another argument of the same call - copy what the other argument reads into a local before the call");
    CHECK(found[2].message ==
          "'this' is passed inout and also used by another argument of the same call - copy what the other argument reads into a local before the call");
    CHECK(found[3].message ==
          "'m' is passed inout and also used by another argument of the same call - copy what the other argument reads into a local before the call");
    CHECK(found[5].message ==
          "'t' is passed inout and also used by another argument of the same call - copy what the other argument reads into a local before the call");
}

TEST_CASE("a member operator called by name is resolved as a named member",
          "[experiments][exclusivity][hunt]") {
    const auto result = translate(
        "V: type = {\n"
        "    public x: int = 1;\n"
        "    operator+=: (inout this, o: V) = { x += o.x; }\n"
        "    operator(): (inout this, o: V) = { x += o.x; }\n"
        "    operator<: (inout this, o: V) -> bool = x < o.x;\n"
        "}\n"
        "main: () = {\n"
        "    a: V = ();\n"
        "    b: V = ();\n"
        "    a.operator+=(a);\n"
        "    a.operator()(a);\n"
        "    _ = a.operator<(a);\n"
        "    a.operator+=(b);\n"
        "    _ = a.x + b.x;\n"
        "}\n");
    const auto found = violations(result);
    for (const auto& issue : found) INFO(issue.span.begin.line << ":" << issue.span.begin.column);
    CHECK(found.size() == 3);
    CHECK(at(result, 10, 18));
    CHECK(at(result, 11, 18));
    CHECK(at(result, 12, 21));
}

TEST_CASE("a call of an overloaded function is checked with the overload chosen",
          "[experiments][exclusivity]") {
    const auto result = translate(
        "f: (inout a: int, b: int) = { a += b; }\n"
        "f: (a: double, b: int) = { }\n"
        "g: (inout a: int, b: int) = { a += b; }\n"
        "g: (inout a: double, b: int) = { }\n"
        "main: () = {\n"
        "    x := 1;\n"
        "    f(x, x);\n"
        "    g(x, x);\n"
        "    f(x * 1.0, x);\n"
        "}\n");
    const auto found = violations(result);
    REQUIRE(found.size() == 2);
    CHECK(found[0].span.begin.line == 7);
    CHECK(found[1].span.begin.line == 8);
}

TEST_CASE("the check runs only when the experiment is enabled", "[experiments][exclusivity]") {
    const auto source = std::string{callees} +
        "main: () = {\n"
        "    x := 1;\n"
        "    two(x, x);\n"
        "}\n";
    const auto off = translate(source, false);
    REQUIRE_FALSE(off.has_errors());
    CHECK(violations(off).empty());
    CHECK(off.cpp1.find("two(x, x);") != std::string::npos);
    CHECK(translate(source).has_errors());
}

TEST_CASE("a use is a mention outside a compile-time context", "[experiments][exclusivity]") {
    const auto result = translate(std::string{callees} +
        "f: () = {\n"                                                 // 5
        "    n := 1;\n"                                               // 6
        "    add(n, sizeof(n));\n"                                    // 7
        "    add(n, :() -> int = n$;());\n"                           // 8
        "    add(n, std::ssize(\"(n)$\"));\n"                         // 9
        "}\n");
    for (const auto& issue : result.diagnostics) INFO(issue.message);
    CHECK(at(result, 8, 12));
    CHECK(at(result, 9, 23));
    CHECK(violations(result).size() == 2);
}

TEST_CASE("parts of an object are disjoint, and callees may be qualified or receivers grouped",
          "[experiments][exclusivity]") {
    const auto result = translate(std::string{callees} +
        "Point: type = { public a: int = 0; public b: int = 0; }\n"  // 5
        "bump: (inout p: Point, n: int) = { p.a += n; }\n"           // 6
        "N: namespace = { g: (inout x: int, y: int) = { x = y; } }\n"  // 7
        "holder: type = {\n"                                          // 8
        "    m: int = 0;\n"                                           // 9
        "    peek: (this, inout x: int) = { x = m; }\n"              // 10
        "    f: (inout this) = {\n"                                   // 11
        "        peek(m);\n"                                          // 12
        "        this.peek(m);\n"                                     // 13
        "    }\n"
        "}\n"
        "f: () = {\n"                                                 // 16
        "    p: Point = ();\n"                                        // 17
        "    add(p.a, p.b);\n"                                        // 18
        "    add(p.a, p.a);\n"                                        // 19
        "    bump(p, p.a);\n"                                         // 20
        "    n := 1;\n"                                               // 21
        "    N::g(n, n);\n"                                           // 22
        "    (p).bump(p.b);\n"                                        // 23
        "}\n");
    for (const auto& issue : result.diagnostics) INFO(issue.message);
    CHECK(at(result, 12, 14));
    CHECK(at(result, 13, 19));
    CHECK_FALSE(at(result, 18, 14));
    const auto found = std::find_if(result.diagnostics.begin(), result.diagnostics.end(),
        [](const auto& issue) { return issue.span.begin.line == 19; });
    REQUIRE(found != result.diagnostics.end());
    CHECK(found->message == "'p.a' is passed inout and also used by another argument of the same call - copy what the other argument reads into a local before the call");
    CHECK(at(result, 20, 13));
    CHECK(at(result, 22, 13));
    CHECK(at(result, 23, 14));
    CHECK(violations(result).size() == 6);
}

TEST_CASE("a member call on a deduced object is checked", "[experiments][exclusivity][review]") {
    const auto result = translate(
        "P: @value type = { public b: int = 0; bump: (inout this, v: int) = { b += v; } }\n"  // 1
        "main: () = {\n"                                                           // 2
        "    q := P();\n"                                                          // 3
        "    q.bump(q.b);\n"                                                       // 4
        "    r: P = ();\n"                                                         // 5
        "    (copy s := r) { s.bump(s.b); }\n"                                     // 6
        "}\n");
    CHECK(at(result, 4, 12));
    CHECK(at(result, 6, 28));
    CHECK(violations(result).size() == 2);
}

TEST_CASE("destructuring and named return initializers are checked once",
          "[experiments][exclusivity][review]") {
    const auto result = translate(std::string{callees} +
        "addr: (inout a: int, b: int) -> int = { a += b; return a; }\n"           // 5
        "f: (inout n: int) -> (r: int = addr(n, n)) = { }\n"                      // 6
        "g: (inout n: int) -> int = {\n"                                          // 7
        "    (a, b) := std::pair(addr(n, n), 1);\n"                               // 8
        "    return a + b;\n"                                                     // 9
        "}\n", true);
    CHECK(at(result, 6, 40));
    CHECK(at(result, 8, 33));
    CHECK(violations(result).size() == 2);
}

TEST_CASE("an argument's parts follow its member paths", "[experiments][exclusivity][review]") {
    const auto result = translate(std::string{callees} +
        "addb: (inout a: int, b: bool) = { if b { a += 1; } } qx: (q: _) -> int = q.x;\n"   // 5
        "Q: type = { public x: int = 0; public y: int = 0; }\n"    // 6
        "P: type = { public a: Q = (); public b: int = 0; }\n"     // 7
        "main: () = {\n"                                           // 8
        "    p: P = ();\n"                                         // 9
        "    addb(p.b, p.a.x < 3);\n"                              // 10
        "    add(p.a.x, p.a.y);\n"                                 // 11
        "    add(p.a.x, p.a.x);\n"                                 // 12
        "    add(p.a.x, qx(p.a));\n"                               // 13
        "}\n");
    CHECK(at(result, 12, 16));
    CHECK(at(result, 13, 19));
    CHECK(violations(result).size() == 2);
    const auto found = violations(result);
    REQUIRE_FALSE(found.empty());
    CHECK(found.front().message ==
          "'p.a.x' is passed inout and also used by another argument of the same call - copy what the other argument reads into a local before the call");
}

TEST_CASE("a call of a library function is not checked", "[experiments][exclusivity][review]") {
    const auto result = translate(
        "#include <vector>\n"                     // 1
        "main: () = {\n"                          // 2
        "    x: std::vector<int> = ();\n"         // 3
        "    x.resize(x.size() + 1);\n"           // 4
        "    x.insert(x.begin(), x[0]);\n"        // 5
        "    std::swap(x, x);\n"                  // 6
        "}\n");
    CHECK(violations(result).empty());
}

TEST_CASE("a violation is located in its own text even when the name is used earlier",
          "[experiments][exclusivity][hunt]") {
    const auto result = translate(std::string{callees} +
        "addr: (inout a: int, b: int) -> int = { a += b; return a; }\n" // 5
        "f: (copy x: int) = {\n"                                      // 6
        "    x = addr(x, x);\n"                                       // 7
        "    while x > 100 next add(x, x) { }\n"                      // 8
        "    while x - 2 > 0 next add(x, x) { }\n"                    // 9
        "    g := :() = { w := 1; v := w + 1; add(w, w); _ = v; };\n" // 10
        "    g();\n"                                                  // 11
        "}\n");
    CHECK(at(result, 7, 17));
    CHECK(at(result, 8, 31));
    CHECK(at(result, 9, 33));
    CHECK(at(result, 10, 45));
    CHECK(violations(result).size() == 4);
}

TEST_CASE("a call of a function that a Cpp1 line overloads is checked with the overload chosen",
          "[experiments][exclusivity][hunt]") {
    const auto source = std::string{
        "two: (inout a: int, inout b: int) = { a += b; }\n"
        "f: (inout x: int) = { two(x, x); two(x, x * 1.0); }\n"};
    const auto copied = translate("void two(int, double);\n" + source);
    REQUIRE(violations(copied).size() == 1);
    CHECK(at(copied, 3, 30));
    const auto referred = translate("void two(int&, double);\n" + source);
    REQUIRE(violations(referred).size() == 2);
    CHECK(at(referred, 3, 41));
}

TEST_CASE("a name that refers to an object is that object", "[experiments][exclusivity][hunt]") {
    const auto result = translate(std::string{callees} +
        "app: (inout v: std::vector<int>, x: int) = { v.push_back(x); }\n"  // 5
        "P: @struct type = { x: int = 0; y: int = 0; }\n"                    // 6
        "main: () = {\n"                                                     // 7
        "    x := 1;\n"                                                      // 8
        "    y := 2;\n"                                                      // 9
        "    (inout q := x) { add(q, x); }\n"                                // 10
        "    (q := x) { add(x, q); }\n"                                      // 11
        "    (copy q := x) { add(x, q); }\n"                                 // 12
        "    (q := y) { add(x, q); }\n"                                      // 13
        "    (q: int = (x)) { add(x, q); }\n"                                // 14
        "    p: P = ();\n"                                                   // 15
        "    (inout q := p) { add(q.x, p.y); add(q.x, p.x); }\n"             // 16
        "    (inout q := p.x) { add(q, p.y); add(q, p.x); }\n"               // 17
        "    v: std::vector<int> = (1, 2);\n"                                // 18
        "    for v do (e) { app(v, e); }\n"                                  // 19
        "    for v do (inout e) { add(e, v[0]); }\n"                         // 20
        "    for v do (copy e) { app(v, e); }\n"                             // 21
        "    w: std::vector<P> = ();\n"                                      // 22
        "    (inout e := w[0]) { add(e.x, w[1].y); }\n"                      // 23
        "    r: cpp1_ref<int> = x;\n"                                        // 24
        "    add(r, x);\n"                                                   // 25
        "    (inout a := x) { (inout b := a) { add(b, x); } }\n"             // 26
        "    for w do (inout e) { add(e.x, e.y); add(e.x, e.x); }\n"         // 27
        "    (inout e := w[0]) { add(e.x, e.y); }\n"                         // 28
        "    for w do (inout e) { for w do (f) { add(e.x, f.y); } }\n"       // 29
        "}\n");
    const auto found = violations(result);
    for (const auto& issue : found) INFO(issue.span.begin.line << ":" << issue.span.begin.column);
    CHECK(at(result, 10, 29));
    CHECK(at(result, 11, 23));
    CHECK(at(result, 16, 46));
    CHECK(at(result, 17, 44));
    CHECK(at(result, 19, 27));
    CHECK(at(result, 20, 33));
    CHECK_FALSE(at(result, 23, 34));
    CHECK(at(result, 25, 12));
    CHECK(at(result, 26, 46));
    // Distinct parts of one element are disjoint; two elements may be one.
    CHECK(at(result, 27, 50));
    CHECK(at(result, 29, 50));
    CHECK(found.size() == 10);
    REQUIRE_FALSE(found.empty());
    CHECK(found.front().message ==
          "'x' is passed inout and also used by another argument of the same call - copy what the other argument reads into a local before the call");
}

TEST_CASE("an object passed move cannot be used by another argument",
          "[experiments][exclusivity][hunt]") {
    const auto result = translate(
        "mv: (move a: std::vector<int>, b: std::vector<int>) = { c := a; _ = b; }\n"   // 1
        "mv2: (move a: std::vector<int>, move b: std::vector<int>) = { _ = a; }\n"     // 2
        "T: type = {\n"                                                                // 3
        "    public m: std::vector<int> = ();\n"                                       // 4
        "    consume: (move this, k: std::vector<int>) = { _ = k; }\n"                 // 5
        "}\n"                                                                          // 6
        "main: () = {\n"                                                               // 7
        "    v: std::vector<int> = (1, 2);\n"                                          // 8
        "    w: std::vector<int> = (1, 2);\n"                                          // 9
        "    mv(move v, v);\n"                                                         // 10
        "    mv(move v, w);\n"                                                         // 11
        "    mv2(move v, move v);\n"                                                   // 12
        "    t: T = ();\n"                                                             // 13
        "    (move t).consume(t.m);\n"                                                 // 14
        "}\n");
    const auto found = violations(result);
    for (const auto& issue : found) INFO(issue.span.begin.line << ":" << issue.span.begin.column);
    CHECK(at(result, 10, 16));
    CHECK(at(result, 12, 22));
    CHECK(at(result, 14, 22));
    CHECK(found.size() == 3);
    REQUIRE_FALSE(found.empty());
    CHECK(found.front().message ==
          "'v' is passed move and also used by another argument of the same call - copy what the other argument reads into a local before the call");
}

TEST_CASE("a default argument is checked", "[experiments][exclusivity][hunt]") {
    const auto result = translate(
        "addr: (inout a: int, b: int) -> int = { a += b; return a; }\n"  // 1
        "gl: int = 1;\n"                                                  // 2
        "T: type = {\n"                                                   // 3
        "    f: (this, a: int = addr(gl, gl)) = { _ = a; }\n"             // 4
        "    s: (a: int = addr(gl, 1)) = { _ = a; }\n"                    // 5
        "}\n"                                                             // 6
        "g: (a: int = addr(gl, gl)) = { _ = a; }\n"                       // 7
        "main: () = {\n"                                                  // 8
        "    l := :(a: int = addr(gl, gl)) = { _ = a; };\n"               // 9
        "    l();\n"                                                      // 10
        "}\n");
    const auto found = violations(result);
    for (const auto& issue : found) INFO(issue.span.begin.line << ":" << issue.span.begin.column);
    CHECK(at(result, 4, 33));
    CHECK(at(result, 7, 23));
    CHECK(at(result, 9, 30));
    CHECK(found.size() == 3);
}

TEST_CASE("a constructor call of a list is checked", "[experiments][exclusivity][hunt]") {
    const auto result = translate(
        "T: type = {\n"                                                             // 1
        "    public v: int = 0;\n"                                                  // 2
        "    operator=: (out this, inout a: int, b: int) = { a += b; v = a; }\n"   // 3
        "}\n"                                                                       // 4
        "gx: int = 1;\n"                                                            // 5
        "U: type = { public t: T = (gx, gx); }\n"                                   // 6
        "gt: T = (gx, gx);\n"                                                       // 7
        "main: () = {\n"                                                            // 8
        "    x := 1;\n"                                                             // 9
        "    y := 2;\n"                                                             // 10
        "    t1: T = (x, x);\n"                                                     // 11
        "    t2 := :T = (x, x);\n"                                                  // 12
        "    (q: T = (x, x)) { _ = q.v; }\n"                                        // 13
        "    t3: T = (x, y);\n"                                                     // 14
        "    _ = t1.v + t2.v + t3.v + x;\n"                                         // 15
        "}\n");
    const auto found = violations(result);
    for (const auto& issue : found) INFO(issue.span.begin.line << ":" << issue.span.begin.column);
    CHECK(at(result, 6, 32));
    CHECK(at(result, 7, 14));
    CHECK(at(result, 11, 17));
    CHECK(at(result, 12, 20));
    CHECK(at(result, 13, 17));
    CHECK(found.size() == 5);
}

TEST_CASE("a qualified name is a use of the object it names", "[experiments][exclusivity][hunt]") {
    const auto result = translate(
        "add: (inout a: int, b: int) = { a += b; }\n"                             // 1
        "g: int = 0;\n"                                                           // 2
        "N: namespace = {\n"                                                      // 3
        "    h: int = 0;\n"                                                       // 4
        "    f: () = { add(h, N::h); add(h, g); }\n"                              // 5
        "}\n"                                                                     // 6
        "T: type = {\n"                                                           // 7
        "    public m: int = 0;\n"                                                // 8
        "    s: int = 0;\n"                                                       // 9
        "    k: (inout this) = { add(T::s, s); add(m, T::m); add(m, T::s); }\n"   // 10
        "}\n"                                                                     // 11
        "main: () = {\n"                                                          // 12
        "    add(N::h, N::h);\n"                                                  // 13
        "    add(::g, g);\n"                                                      // 14
        "    add(::g, sizeof(::g));\n"                                            // 15
        "    add(N::h, g);\n"                                                     // 16
        "}\n");
    const auto found = violations(result);
    for (const auto& issue : found) INFO(issue.span.begin.line << ":" << issue.span.begin.column);
    CHECK(at(result, 5, 22));
    CHECK(at(result, 10, 35));
    CHECK(at(result, 10, 46));
    CHECK(at(result, 13, 15));
    CHECK(at(result, 14, 14));
    CHECK(found.size() == 5);
}

TEST_CASE("a let-else name and a pattern test's binding refer into their value",
          "[experiments][exclusivity][hunt]") {
    const auto result = translate(
        "#include <variant>\n"                                                      // 1
        "setv: (inout a: std::variant<int, double>, b: int) = { a = 2.5 + b; }\n"   // 2
        "add: (inout a: int, b: int) = { a += b; }\n"                               // 3
        "f: (inout v: std::variant<int, double>) -> int = {\n"                      // 4
        "    w: std::variant<int, double> = 1;\n"                                   // 5
        "    n := v as int else { return 0; }\n"                                    // 6
        "    setv(v, n);\n"                                                         // 7
        "    setv(w, n);\n"                                                         // 8
        "    if v is int as m { setv(v, m); }\n"                                    // 9
        "    if w is int as k { setv(v, k); add(k, k); }\n"                         // 10
        "    return 1;\n"                                                           // 11
        "}\n", true);
    const auto found = violations(result);
    for (const auto& issue : found) INFO(issue.span.begin.line << ":" << issue.span.begin.column);
    CHECK(at(result, 7, 13));
    CHECK(at(result, 9, 32));
    CHECK(at(result, 10, 43));
    CHECK(found.size() == 3);
}

TEST_CASE("a function's contracts are checked", "[experiments][exclusivity][hunt]") {
    const auto result = translate(
        "chk: (inout a: int, b: int) -> bool = { a += b; return a > 0; }\n"        // 1
        "f: (inout x: int) pre(chk(x, x)) post(chk(x, x$)) = { x += 1; }\n"        // 2
        "g: (inout x: int) -> (r: int) post(chk(r, r)) = { r = x; }\n"             // 3
        "h: (inout x: int) pre<unevaluated>(chk(x, x)) = { x += 1; }\n");          // 4
    const auto found = violations(result);
    for (const auto& issue : found) INFO(issue.span.begin.line << ":" << issue.span.begin.column);
    CHECK(at(result, 2, 30));
    CHECK(at(result, 3, 43));
    CHECK(found.size() == 2);
}

TEST_CASE("a name an inspect alternative binds refers into the subject",
          "[experiments][exclusivity][hunt]") {
    const auto result = translate(
        "#include <variant>\n"                                                      // 1
        "V: type == std::variant<int, double>;\n"                                   // 2
        "setv: (inout a: V, b: int) -> int = { a = 2.5; return b; }\n"              // 3
        "f: (inout v: V, inout w: V) -> int = {\n"                                  // 4
        "    x := inspect v -> int { is int as m = setv(v, m); is _ = 0; };\n"      // 5
        "    y := inspect v -> int { is int as m = setv(w, m); is _ = 0; };\n"      // 6
        "    z := inspect v -> int { is int as m if m > 0 = setv(v, sizeof(m)); is _ = 0; };\n"
        "    return x + y + z;\n"
        "}\n", true);
    const auto found = violations(result);
    for (const auto& issue : found) INFO(issue.span.begin.line << ":" << issue.span.begin.column);
    CHECK(at(result, 5, 51));
    CHECK(found.size() == 1);
}

TEST_CASE("a name a nested inspect of an alternative's binding binds refers into the outer subject",
          "[experiments][exclusivity][hunt]") {
    const auto result = translate(
        "#include <variant>\n"                                                      // 1
        "V: type == std::variant<int, double>;\n"                                   // 2
        "setv: (inout a: V, b: int) -> int = { a = 2.5; return b; }\n"              // 3
        "f: (inout v: V, inout w: V) -> int = {\n"                                  // 4
        "    a := inspect v -> int { is int as m = inspect m -> int { is _ as k = setv(v, k); }; is _ = 0; };\n"
        "    b := inspect v -> int { is int as m = inspect w -> int { is int as m = setv(v, m); is _ = 0; }; is _ = 0; };\n"
        "    c := inspect v -> int { is int as m = inspect m -> int { is _ as k = setv(w, k); }; is _ = 0; };\n"
        "    d := inspect v -> int { is int as m = inspect m -> int { is int as k if setv(v, k) > 0 = 1; is _ = 0; }; is _ = 0; };\n"
        "    return a + b + c + d;\n"
        "}\n", true);
    const auto found = violations(result);
    for (const auto& issue : found) INFO(issue.span.begin.line << ":" << issue.span.begin.column);
    CHECK(at(result, 5, 82));
    CHECK(at(result, 8, 85));
    CHECK(found.size() == 2);
}

TEST_CASE("a name a for-comprehension initializes is an element of its range",
          "[experiments][exclusivity][comprehension][hunt]") {
    const auto result = translate(
        "#include <vector>\n"                                                       // 1
        "app: (inout v: std::vector<int>, x: int) = { v.push_back(x); }\n"          // 2
        "f: (inout vs: std::vector<int>, inout ws: std::vector<int>) = {\n"         // 3
        "    r := for vs do (e) yield e + 1;\n"                                     // 4
        "    for r do (e) app(vs, e);\n"                                            // 5
        "    for r do (e) app(ws, e);\n"                                            // 6
        "    (s := for (for vs do (x) yield x) do (y) yield y) app(vs, s.front());\n"  // 7
        "    t := r;\n"                                                             // 8
        "    app(ws, t.front());\n"                                                 // 9
        "}\n", true, {"comprehension"});
    const auto found = violations(result);
    for (const auto& issue : found) INFO(issue.span.begin.line << ":" << issue.span.begin.column);
    CHECK(at(result, 5, 26));
    CHECK(at(result, 7, 63));
    CHECK(found.size() == 2);
}

TEST_CASE("an integer-literal subscript is a part of its object", "[experiments][exclusivity][hunt]") {
    const auto result = translate(std::string{callees} +
        "P: type = { public x: int = 0; public y: int = 0; }\n"
        "f: (inout v: std::vector<P>) = {\n"
        "    two(v[0].x, v[0].y);\n"
        "    two(v[0].x, v[1].x);\n"
        "    two(v[0].x, v[0].x);\n"
        "    (inout e := v[0]) two(e.x, v[0].y);\n"
        "    (inout g := v[0]) two(g.x, v[0].x);\n"
        "}\n");
    const auto line = [&](std::uint32_t row) {
        return std::ranges::any_of(violations(result),
            [&](const auto& issue) { return issue.span.begin.line == row; });
    };
    const auto first = static_cast<std::uint32_t>(
        std::ranges::count(callees, '\n') + 3);
    CHECK_FALSE(line(first));
    CHECK_FALSE(line(first + 1));
    CHECK(line(first + 2));
    CHECK_FALSE(line(first + 3));
    CHECK(line(first + 4));
}

TEST_CASE("a literal subscript through an aliasing_index operator may be any element",
          "[experiments][exclusivity][hunt]") {
    const auto result = translate(std::string{callees} +
        "struct ring {\n"
        "    int data[2] = {};\n"
        "    [[cpp2::aliasing_index]] int& operator[](int i) { return data[i % 2]; }\n"
        "};\n"
        "f: (inout v: std::vector<int>, inout r: ring) = {\n"
        "    two(v[0], v[1]);\n"
        "    two(r[0], r[2]);\n"
        "}\n");
    const auto line = [&](std::uint32_t row) {
        return std::ranges::any_of(violations(result),
            [&](const auto& issue) { return issue.span.begin.line == row; });
    };
    const auto first = static_cast<std::uint32_t>(std::ranges::count(callees, '\n') + 6);
    CHECK_FALSE(line(first));
    CHECK(line(first + 1));
}

TEST_CASE("a comprehension over an optional holds a value of its own",
          "[experiments][exclusivity][comprehension][hunt]") {
    const auto result = translate(
        "two: (inout a: std::optional<int>, inout b: std::optional<int>) = { }\n"
        "f: (inout o: std::optional<int>) = {\n"
        "    q: std::optional<int> = for o do (i) yield i + 1;\n"
        "    two(o, q);\n"
        "    _ = q;\n"
        "}\n", true, {"comprehension"});
    CHECK(violations(result).empty());
}

TEST_CASE("a pointee is a part of its pointer", "[experiments][exclusivity][hunt]") {
    const auto result = translate(std::string{callees} +
        "P: type = { public x: int = 0; public y: int = 0; }\n"
        "repoint: (inout p: *P, inout x: int) = { x++; }\n"
        "f: (inout pp: *P) = {\n"
        "    two(pp*.x, pp*.y);\n"
        "    two(pp*.x, pp*.x);\n"
        "    repoint(pp, pp*.x);\n"
        "}\n");
    const auto found = violations(result);
    for (const auto& issue : found) INFO(issue.span.begin.line << ":" << issue.span.begin.column);
    CHECK(at(result, 9, 16));
    CHECK(found.size() == 1);
}

TEST_CASE("the pointee of a type other than a raw pointer overlaps it",
          "[experiments][exclusivity][hunt]") {
    const auto result = translate(std::string{callees} +
        "P: type = { public x: int = 0; }\n"
        "reset_use: (inout u: std::unique_ptr<P>, inout x: int) = { u.reset(); x += 1; }\n"
        "reset_opt: (inout o: std::optional<int>, inout x: int) = { o.reset(); x += 1; }\n"
        "f: (inout u: std::unique_ptr<P>, inout o: std::optional<int>) = {\n"
        "    reset_use(u, u*.x);\n"
        "    reset_opt(o, o*);\n"
        "}\n");
    const auto found = violations(result);
    for (const auto& issue : found) INFO(issue.span.begin.line << ":" << issue.span.begin.column);
    CHECK(at(result, 9, 18));
    CHECK(at(result, 10, 18));
    CHECK(found.size() == 2);
}

TEST_CASE("the pointee of a raw pointer reached through a dereference does not overlap it",
          "[experiments][exclusivity][hunt]") {
    const auto result = translate(std::string{callees} +
        "N: type = { public next: *N; public v: int = 0; operator=: (out this, n: *N) = { next = n; } }\n"
        "relink: (inout p: *N, inout x: _) = { }\n"
        "f: (pp: *N, rr: **N) = {\n"
        "    relink(pp*.next, pp*.next*.v);\n"
        "    relink(rr*, rr**.v);\n"
        "    relink(rr*, rr*);\n"
        "}\n");
    const auto found = violations(result);
    for (const auto& issue : found) INFO(issue.span.begin.line << ":" << issue.span.begin.column);
    CHECK(at(result, 10, 17));
    CHECK(found.size() == 1);
}

TEST_CASE("an address dereferenced names its object", "[experiments][exclusivity][hunt]") {
    const auto result = translate(std::string{callees} +
        "P: type = { public a: int = 0; public b: int = 0; }\n"
        "f: (inout x: int, inout p: P) = {\n"
        "    add(x&*, x);\n"
        "    add(x&*&*, x);\n"
        "    add(p&*.a, p.a);\n"
        "    add(p&*.a, p.b);\n"
        "}\n");
    const auto found = violations(result);
    for (const auto& issue : found) INFO(issue.span.begin.line << ":" << issue.span.begin.column);
    CHECK(at(result, 7, 14));
    CHECK(at(result, 8, 16));
    CHECK(at(result, 9, 16));
    CHECK(found.size() == 3);
}

TEST_CASE("the check passes each argument as the callee that the facts give takes it",
          "[experiments][exclusivity][facts]") {
    using cppfrontier::passing;
    auto program = with_facts(
        "add: (inout a: int, b: int) = { a += b; }\n"   // 1
        "main: () = {\n"                                // 2
        "    x := 1;\n"                                 // 3
        "    add(x, x);\n"                              // 4
        "    _ = x;\n"                                  // 5
        "}\n");
    const auto call = program.node(4, 5, cppfrontier::node_kind::call);
    // A call whose callee is unknown is not checked.
    CHECK(program.check().empty());
    program.known.callees[{call, cppfrontier::pattern_context}] = program.callee({passing::in, passing::in});
    CHECK(program.check().empty());
    program.known.callees[{call, cppfrontier::pattern_context}] = program.callee({passing::out, passing::in});
    auto found = program.check();
    REQUIRE(found.size() == 1);
    CHECK(found.front().span.begin == cppfrontier::source_position{4, 12});
    CHECK(found.front().message == "'x' is passed out and also used by another argument of the same call - copy what the other argument reads into a local before the call");
    // A function declared outside the file, a library's, is not checked.
    auto library = program.callee({passing::inout, passing::in});
    library.cpp2_declaration.reset();
    library.function = program.known.add_decl({.qualified_name = "lib::add"});
    program.known.callees[{call, cppfrontier::pattern_context}] = library;
    CHECK(program.check().empty());
}

TEST_CASE("a template's call is checked in each instantiation",
          "[experiments][exclusivity][facts]") {
    using cppfrontier::passing;
    auto program = with_facts(
        "add: (inout a: int, b: int) = { a += b; }\n"   // 1
        "g: <T> (inout x: T) = { add(x, x); }\n");      // 2
    const auto call = program.node(2, 25, cppfrontier::node_kind::call);
    const auto g = program.node(2, 1, cppfrontier::node_kind::declaration);
    const auto ints = program.known.add_instantiation(g, "g<int>");
    const auto longs = program.known.add_instantiation(g, "g<long>");
    program.known.callees[{call, longs}] = program.callee({passing::in, passing::in});
    // The pattern's call is dependent: it has no callee.
    CHECK(program.check().empty());
    program.known.callees[{call, ints}] = program.callee({passing::inout, passing::in});
    const auto found = program.check();
    REQUIRE(found.size() == 1);
    CHECK(found.front().span.begin == cppfrontier::source_position{2, 32});
    CHECK(found.front().message ==
          "'x' is passed inout and also used by another argument of the same call - copy what the other argument reads into a local before the call (in `g<int>`)");
}

TEST_CASE("a member function called on the implicit this uses it", "[experiments][exclusivity]") {
    const auto result = translate(
        "T: type = {\n"                                   // 1
        "    public m: int = 0;\n"                        // 2
        "    get: (this, inout k: int) = { k = m; }\n"    // 3
        "    run: (inout this) = { get(m); }\n"           // 4
        "}\n");
    const auto found = violations(result);
    REQUIRE(found.size() == 1);
    CHECK(at(result, 4, 31));
    CHECK(found.front().message == "'m' is passed inout and also used by another argument of the same call - copy what the other argument reads into a local before the call");
}

TEST_CASE("a view argument made from the object passed inout mentions it", "[exclusivity]") {
    const auto result = translate(R"(f: (inout v: std::vector<int>, s: std::span<int>) = { v.push_back(s[0]); }
main: () = {
    v: std::vector<int> = (1, 2);
    f(v, std::span(v));
    s := std::span(v);
    f(v, s);
    _ = v;
}
)");
    CHECK(at(result, 4, 20));
    CHECK(violations(result).size() == 1);
}
