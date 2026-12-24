#include <catch2/catch_all.hpp>
#include <cppfrontier/language_server.hpp>
#include "test_support.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <filesystem>
#include <future>
#include <ranges>
#include <string>
#include <vector>

TEST_CASE("language server reports symbols", "[language-server]") {
    cppfrontier::language_server server;
    auto symbols = server.open_document({"file:///hello.cpp2", 7, "hello: () = \"hello\";\n"});
    CHECK(symbols.version == 7);
    REQUIRE(symbols.symbols.size() == 1);
    CHECK(symbols.symbols[0].name == "hello");
    CHECK(symbols.symbols[0].kind == cppfrontier::declaration_kind::function);
    CHECK(symbols.symbols[0].id != cppfrontier::invalid_symbol);
    CHECK(server.diagnostics("file:///hello.cpp2", 7).empty());
}

TEST_CASE("language server resolves a call to its declaration", "[language-server]") {
    const auto source = std::string{
        "name: () -> int = { return 1; }\n"
        "main: () -> int = { return name(); }\n"};

    cppfrontier::language_server server;
    const auto symbols = server.open_document({"file:///definitions.cpp2", 3, source});
    REQUIRE(symbols.symbols.size() == 2);
    const auto& name = symbols.symbols[0];
    CHECK(name.name == "name");

    const auto definition = server.goto_definition("file:///definitions.cpp2", 3, {2, 28});
    CHECK(definition.found);
    CHECK(definition.span.begin.line == name.span.begin.line);
    CHECK(definition.span.begin.column == name.span.begin.column);
}

TEST_CASE("language server ignores stale document versions", "[language-server]") {
    cppfrontier::language_server server;
    server.open_document({"file:///stale.cpp2", 1, "first: () = { }\n"});
    const auto symbols = server.open_document({"file:///stale.cpp2", 2, "second: () = { }\n"});

    REQUIRE(symbols.symbols.size() == 1);
    CHECK(symbols.symbols[0].name == "second");
    CHECK(server.diagnostics("file:///stale.cpp2", 1).empty());
    CHECK_FALSE(server.goto_definition("file:///stale.cpp2", 1, {1, 1}).found);
}

TEST_CASE("language server does not treat declaration names as references", "[language-server][symbols]") {
    cppfrontier::language_server server;
    server.open_document({"file:///declaration.cpp2", 1, "name: () = \"hello\";\n"});

    CHECK_FALSE(server.goto_definition("file:///declaration.cpp2", 1, {1, 1}).found);
}

TEST_CASE("language server prefers a local declaration over a global name", "[language-server][symbols]") {
    const auto source = std::string{
        "value: () -> int = { return 1; }\n"
        "main: () -> int = {\n"
        "    value := 2;\n"
        "    return value;\n"
        "}\n"};
    cppfrontier::language_server server;
    const auto symbols = server.open_document({"file:///shadow.cpp2", 1, source});
    REQUIRE(symbols.symbols.size() == 3);

    const auto definition = server.goto_definition("file:///shadow.cpp2", 1, {4, 12});
    REQUIRE(definition.found);
    CHECK(definition.span.begin.line == 3);
}

TEST_CASE("language server resolves type names to their declarations", "[language-server][symbols]") {
    const auto source = std::string{
        "widget: type = { value: int = 0; }\n"
        "main: () -> int = { item: widget = (); return item.value; }\n"};
    cppfrontier::language_server server;
    server.open_document({"file:///types.cpp2", 1, source});

    const auto type = server.goto_definition("file:///types.cpp2", 1, {2, 27});
    REQUIRE(type.found);
    CHECK(type.span.begin.line == 1);
    CHECK(type.span.begin.column == 1);
    const auto member = server.goto_definition("file:///types.cpp2", 1, {2, 52});
    REQUIRE(member.found);
    CHECK(member.span.begin.line == 1);
    CHECK(member.span.begin.column == 18);
}

TEST_CASE("language server resolves member access only to type members", "[language-server][symbols]") {
    const auto source = std::string{
        "N: namespace = { size: int = 1; }\n"
        "main: () -> int = { v: std::vector<int> = (); return v.size(); }\n"};
    cppfrontier::language_server server;
    server.open_document({"file:///member-scope.cpp2", 1, source});

    // `std::vector<int>::size`, in the standard library, not `N::size`.
    const auto size = server.goto_definition("file:///member-scope.cpp2", 1, {2, 56});
    REQUIRE(size.found);
    CHECK_FALSE(size.path.empty());
    CHECK(size.uri != "file:///member-scope.cpp2");
}

TEST_CASE("language server resolves the innermost block declaration", "[language-server][symbols]") {
    const auto source = std::string{
        "main: () -> int = {\n"
        "    value := 1;\n"
        "    {\n"
        "        value := 2;\n"
        "        return value;\n"
        "    }\n"
        "}\n"};
    cppfrontier::language_server server;
    server.open_document({"file:///nested.cpp2", 1, source});

    const auto definition = server.goto_definition("file:///nested.cpp2", 1, {5, 16});
    REQUIRE(definition.found);
    CHECK(definition.span.begin.line == 4);
}

TEST_CASE("language server resolves a parameter to its declaration", "[language-server][symbols]") {
    const auto source = std::string{
        "identity: (value: int) -> int = { return value; }\n"};
    cppfrontier::language_server server;
    server.open_document({"file:///parameter.cpp2", 1, source});

    const auto definition = server.goto_definition("file:///parameter.cpp2", 1, {1, 43});
    REQUIRE(definition.found);
    CHECK(definition.span.begin.line == 1);
    CHECK(definition.span.begin.column == 12);
}

TEST_CASE("language server resolves locals in member functions", "[language-server][symbols][types]") {
    const auto source = std::string{
        "Widget: type = {\n"
        "    read: (this) -> int = {\n"
        "        value := 2;\n"
        "        return value;\n"
        "    }\n"
        "}\n"};
    cppfrontier::language_server server;
    server.open_document({"file:///member.cpp2", 1, source});

    const auto definition = server.goto_definition("file:///member.cpp2", 1, {4, 16});
    REQUIRE(definition.found);
    CHECK(definition.span.begin.line == 3);
}

TEST_CASE("language server resolves value members after dot", "[language-server][symbols][types]") {
    const auto source = std::string{
        "Widget: type = {\n"
        "    value: int = 42;\n"
        "}\n"
        "main: () -> int = {\n"
        "    item: Widget = ();\n"
        "    return item.value;\n"
        "}\n"};
    cppfrontier::language_server server;
    server.open_document({"file:///member-value.cpp2", 1, source});

    const auto definition = server.goto_definition("file:///member-value.cpp2", 1, {6, 17});
    REQUIRE(definition.found);
    CHECK(definition.span.begin.line == 2);
}

TEST_CASE("language server resolves a member-function parameter", "[language-server][symbols][types]") {
    const auto source = std::string{
        "Widget: type = {\n"
        "    add: (this, amount: int) -> int = {\n"
        "        return amount;\n"
        "    }\n"
        "}\n"};
    cppfrontier::language_server server;
    server.open_document({"file:///member-parameter.cpp2", 1, source});

    const auto definition = server.goto_definition("file:///member-parameter.cpp2", 1, {3, 16});
    REQUIRE(definition.found);
    CHECK(definition.span.begin.line == 2);
    CHECK(definition.span.begin.column == 17);
}

TEST_CASE("language server resolves qualified names declared later", "[language-server][symbols][qualified]") {
    const auto source = std::string{
        "main: () -> int = { return tools::answer(); }\n"
        "tools: namespace = {\n"
        "    answer: () -> int = 42;\n"
        "}\n"};
    cppfrontier::language_server server;
    const auto symbols = server.open_document({"file:///qualified.cpp2", 1, source});
    REQUIRE(symbols.symbols.size() >= 3);

    const auto definition = server.goto_definition("file:///qualified.cpp2", 1, {1, 35});
    REQUIRE(definition.found);
    CHECK(definition.span.begin.line == 3);
}

TEST_CASE("language server resolves qualified type members", "[language-server][symbols][qualified][types]") {
    const auto source = std::string{
        "main: () -> int = { return Widget::answer(); }\n"
        "Widget: type = {\n"
        "    answer: () -> int = 42;\n"
        "}\n"};
    cppfrontier::language_server server;
    server.open_document({"file:///qualified-type.cpp2", 1, source});

    const auto definition = server.goto_definition("file:///qualified-type.cpp2", 1, {1, 36});
    REQUIRE(definition.found);
    CHECK(definition.span.begin.line == 3);
}

TEST_CASE("language server resolves captures, statement and range parameters, and using",
          "[language-server][symbols][review]") {
    const auto source = std::string{
        "N: namespace = { f: (x: int) -> int = x; }\n"
        "T: type = {\n"
        "    public m: int = 1;\n"
        "    g: (this) -> int = {\n"
        "        l := :() -> int = m;\n"
        "        return l();\n"
        "    }\n"
        "}\n"
        "main: () -> int = {\n"
        "    x := 1;\n"
        "    l := :(x: int) -> int = x + x$;\n"
        "    do { x := 2; _ = x; } while x < 0;\n"
        "    (copy y := x) { _ = y; }\n"
        "    for (1, 2) do (e) { _ = e; }\n"
        "    using N::f;\n"
        "    return f(x) + l(x);\n"
        "}\n"};
    cppfrontier::language_server server;
    server.open_document({"file:///probe.cpp2", 1, source});
    const auto at = [&](std::uint32_t line, std::uint32_t column) {
        const auto found = server.goto_definition("file:///probe.cpp2", 1, {line, column});
        if (!found.found) return std::string{"none"};
        return std::to_string(found.span.begin.line) + ":" +
            std::to_string(found.span.begin.column);
    };
    // A member through this in a function expression.
    CHECK(at(5, 27) == "3:5");
    // A function expression's parameter, and a capture of the local it hides.
    CHECK(at(11, 29) == "11:12");
    CHECK(at(11, 33) == "10:5");
    // A do condition is outside the body.
    CHECK(at(12, 33) == "10:5");
    // A statement parameter's initializer and the parameter.
    CHECK(at(13, 17) == "10:5");
    CHECK(at(13, 26) == "13:11");
    CHECK(at(14, 30) == "14:20");
    // A using-declaration names its target.
    CHECK(at(16, 12) == "1:18");
}

TEST_CASE("language server resolves a dereference to its pointer", "[language-server][symbols]") {
    const auto source = std::string{
        "main: () -> int = {\n"
        "    a := 1;\n"
        "    p := a&;\n"
        "    return p*;\n"
        "}\n"};
    cppfrontier::language_server server;
    server.open_document({"file:///dereference.cpp2", 1, source});

    const auto definition = server.goto_definition("file:///dereference.cpp2", 1, {4, 12});
    CHECK(definition.found);
    CHECK(definition.span.begin.line == 3);
    CHECK(definition.span.begin.column == 5);
}

TEST_CASE("language server lists only the names the source declares", "[language-server][hunt]") {
    const auto source = std::string{
        "color: @enum type = { red; green; }\n"
        "point: @value type = { public x: int = 0; }\n"
        "u: @union type = { i: int; }\n"
        "main: () = {\n"
        "    (copy n := 1) while n > 0 next n-- { }\n"
        "    f := :(a: int) = a;\n"
        "}\n"};
    cppfrontier::language_server server;
    const auto symbols = server.open_document({"file:///declared.cpp2", 1, source});
    auto names = std::vector<std::string>{};
    for (const auto& symbol : symbols.symbols) names.push_back(symbol.name);
    CHECK(names == std::vector<std::string>{
        "color", "red", "green", "point", "x", "u", "i", "main", "n", "f", "a"});
}

TEST_CASE("language server resolves an enumerator to where it is written", "[language-server][hunt]") {
    const auto source = std::string{
        "color: @enum type = { red; green; }\n"
        "main: () = { c := color::green; }\n"};
    cppfrontier::language_server server;
    server.open_document({"file:///enumerator.cpp2", 1, source});

    const auto definition = server.goto_definition("file:///enumerator.cpp2", 1, {2, 27});
    CHECK(definition.found);
    CHECK(definition.span.begin.line == 1);
    CHECK(definition.span.begin.column == 28);
}

TEST_CASE("language server resolves generated members to the source declarations",
          "[language-server][hunt]") {
    const auto source = std::string{
        "u: @union type = {\n"
        "    i: int;\n"
        "}\n"
        "main: () = {\n"
        "    x: u = ();\n"
        "    x.set_i(1);\n"
        "    _ = x.i();\n"
        "}\n"};
    cppfrontier::language_server server;
    server.open_document({"file:///generated.cpp2", 1, source});

    // `set_i` is generated for the alternative `i`; `i()` replaces it.
    auto definition = server.goto_definition("file:///generated.cpp2", 1, {6, 8});
    CHECK(definition.found);
    CHECK(definition.span.begin.line == 2);
    CHECK(definition.span.begin.column == 5);
    definition = server.goto_definition("file:///generated.cpp2", 1, {7, 11});
    CHECK(definition.found);
    CHECK(definition.span.begin.line == 2);
    CHECK(definition.span.begin.column == 5);
}

TEST_CASE("language server resolves a UFCS call to the function it calls", "[language-server][symbols][hunt]") {
    const auto source = std::string{
        "widget: type = { size: (this) -> int = 1; }\n"
        "twice: (n: int) -> int = n * 2;\n"
        "area: (w: widget) -> int = w.size();\n"
        "main: () -> int = { w: widget = (); n: int = 3; return w.area() + n.twice() + 4.twice() + w.size(); }\n"};
    cppfrontier::language_server server;
    server.open_document({"file:///ufcs.cpp2", 1, source});

    const auto at = [&](std::uint32_t column) {
        return server.goto_definition("file:///ufcs.cpp2", 1, {4, column});
    };
    const auto area = at(58);
    REQUIRE(area.found);
    CHECK(area.span.begin.line == 3);
    const auto twice = at(69);
    REQUIRE(twice.found);
    CHECK(twice.span.begin.line == 2);
    const auto literal = at(81);
    REQUIRE(literal.found);
    CHECK(literal.span.begin.line == 2);
    const auto member = at(93);
    REQUIRE(member.found);
    CHECK(member.span.begin.line == 1);
    CHECK(member.span.begin.column == 18);
}

TEST_CASE("language server resolves a UFCS call to the function of the receiver type's namespace",
          "[language-server][symbols][hunt]") {
    const auto source = std::string{
        "geo: namespace = {\n"
        "    point: type = { public x: int = 1; Inner: type = { } }\n"
        "    scale: (p: point, k: int) -> int = p.x * k;\n"
        "    peek: (i: point::Inner) -> int = 2;\n"
        "}\n"
        "P: type == geo::point;\n"
        "main: () -> int = { p: geo::point = (); q: P = (); i: geo::point::Inner = (); return p.scale(3) + q.scale(2) + i.peek(); }\n"};
    cppfrontier::language_server server;
    server.open_document({"file:///adl.cpp2", 1, source});

    const auto line = [&](std::uint32_t column) {
        const auto found = server.goto_definition("file:///adl.cpp2", 1, {7, column});
        return found.found ? found.span.begin.line : 0;
    };
    CHECK(line(89) == 3);    // p.scale(3)
    CHECK(line(102) == 3);   // q.scale(2), through the alias
    CHECK(line(115) == 4);   // i.peek(): the namespace of the outermost type
}

TEST_CASE("language server resolves a UFCS call to the function a member hides",
          "[language-server][symbols][hunt]") {
    const auto source = std::string{
        "lib: namespace = { item: type = { } scale: (i: item, k: int) -> int = k; }\n"
        "holder: type = {\n"
        "    scale: (this) -> int = 1;\n"
        "    use: (this, i: lib::item) -> int = i.scale(3) + scale();\n"
        "}\n"};
    cppfrontier::language_server server;
    server.open_document({"file:///hidden.cpp2", 1, source});
    const auto at = [&](std::uint32_t column) {
        const auto found = server.goto_definition("file:///hidden.cpp2", 1, {4, column});
        return found.found ? std::pair{found.span.begin.line, found.span.begin.column}
                           : std::pair{0u, 0u};
    };
    CHECK(at(42) == std::pair{1u, 37u});   // i.scale(3) calls lib::scale
    CHECK(at(53) == std::pair{3u, 5u});    // scale() the member
}

TEST_CASE("language server resolves a namespace alias to the alias", "[language-server][qualified][hunt]") {
    const auto source = std::string{
        "geo: namespace = { f: () -> int = 1; }\n"
        "G: namespace == geo;\n"
        "main: () -> int = G::f() + geo::f();\n"};
    cppfrontier::language_server server;
    server.open_document({"file:///alias.cpp2", 1, source});
    const auto at = [&](std::uint32_t column) {
        const auto found = server.goto_definition("file:///alias.cpp2", 1, {3, column});
        return found.found ? std::pair{found.span.begin.line, found.span.begin.column}
                           : std::pair{0u, 0u};
    };
    CHECK(at(19) == std::pair{2u, 1u});    // G
    CHECK(at(22) == std::pair{1u, 20u});   // G::f
    CHECK(at(28) == std::pair{1u, 1u});    // geo
}

TEST_CASE("language server resolves each qualifier of a qualified name", "[language-server][qualified][hunt]") {
    const auto source = std::string{
        "outer: namespace = { inner: namespace = { f: () -> int = 1; } }\n"
        "color: @enum type = { red; }\n"
        "main: () -> int = { c := color::red; return outer::inner::f(); }\n"};
    cppfrontier::language_server server;
    server.open_document({"file:///qualifiers.cpp2", 1, source});

    const auto line_of = [&](std::uint32_t column) {
        const auto definition = server.goto_definition("file:///qualifiers.cpp2", 1, {3, column});
        return definition.found ? std::pair{definition.span.begin.line, definition.span.begin.column}
                                : std::pair{0u, 0u};
    };
    CHECK(line_of(26) == std::pair{2u, 1u});   // color
    CHECK(line_of(31) == std::pair{2u, 1u});   // the `::` after color
    CHECK(line_of(33) == std::pair{2u, 23u});  // red
    CHECK(line_of(45) == std::pair{1u, 1u});   // outer
    CHECK(line_of(52) == std::pair{1u, 22u});  // inner
    CHECK(line_of(59) == std::pair{1u, 43u});  // f
}

TEST_CASE("language server resolves a member of that", "[language-server][types][hunt]") {
    const auto source = std::string{
        "counter: type = {\n"
        "    total: int = 0;\n"
        "    operator=: (out this, that) = { total = that.total; }\n"
        "}\n"};
    cppfrontier::language_server server;
    server.open_document({"file:///that.cpp2", 1, source});

    const auto definition = server.goto_definition("file:///that.cpp2", 1, {3, 51});
    REQUIRE(definition.found);
    CHECK(definition.span.begin.line == 2);
    CHECK(definition.span.begin.column == 5);
}

TEST_CASE("language server places a static local at its name", "[language-server][hunt]") {
    const auto source = std::string{
        "next: () -> int = { static count: int = 0; static step := 2; count += step; return count; }\n"};
    cppfrontier::language_server server;
    const auto symbols = server.open_document({"file:///static.cpp2", 1, source});
    REQUIRE(symbols.symbols.size() == 3);
    CHECK(symbols.symbols[1].name == "count");
    CHECK(symbols.symbols[1].span.begin.column == 28);
    CHECK(symbols.symbols[2].name == "step");
    CHECK(symbols.symbols[2].span.begin.column == 51);
    const auto definition = server.goto_definition("file:///static.cpp2", 1, {1, 72});
    REQUIRE(definition.found);
    CHECK(definition.span.begin.column == 51);
}

TEST_CASE("language server resolves each qualifier after a template argument list",
          "[language-server][qualified][hunt]") {
    const auto source = std::string{
        "t: <T> type = { mode: @enum type = { a; b; } inner: type = { deeper: type = { k: int == 1; } } }\n"
        "main: () = { _ = t<int>::mode::b; _ = t<int>::inner::deeper::k; }\n"};
    cppfrontier::language_server server;
    server.open_document({"file:///specialized.cpp2", 1, source});

    const auto at = [&](std::uint32_t column) {
        const auto definition = server.goto_definition("file:///specialized.cpp2", 1, {2, column});
        return definition.found ? std::pair{definition.span.begin.line, definition.span.begin.column}
                                : std::pair{0u, 0u};
    };
    CHECK(at(26) == std::pair{1u, 17u});  // mode
    CHECK(at(32) == std::pair{1u, 41u});  // b
    CHECK(at(47) == std::pair{1u, 46u});  // inner
    CHECK(at(54) == std::pair{1u, 62u});  // deeper
    CHECK(at(62) == std::pair{1u, 79u});  // k
}

TEST_CASE("language server resolves a name after a leading :: at file scope",
          "[language-server][qualified][hunt]") {
    const auto source = std::string{
        "x: int = 1;\n"
        "N: namespace = { x: int = 2; f: () -> int = ::x; }\n"
        "k: (x: int) -> int = { N: int = 3; return x + ::x + ::N::x + N; }\n"
        "v: std::vector<int> = (); value_type: type == int; t: decltype(v)::value_type = 1;\n"};
    cppfrontier::language_server server;
    server.open_document({"file:///global.cpp2", 1, source});

    const auto at = [&](std::uint32_t line, std::uint32_t column) {
        const auto definition = server.goto_definition("file:///global.cpp2", 1, {line, column});
        return definition.found ? std::pair{definition.span.begin.line, definition.span.begin.column}
                                : std::pair{0u, 0u};
    };
    CHECK(at(2, 47) == std::pair{1u, 1u});   // ::x in N
    CHECK(at(3, 43) == std::pair{3u, 5u});   // the parameter x
    CHECK(at(3, 49) == std::pair{1u, 1u});   // ::x
    CHECK(at(3, 55) == std::pair{2u, 1u});   // N in ::N::x
    CHECK(at(3, 58) == std::pair{2u, 18u});  // x in ::N::x
    CHECK(at(3, 62) == std::pair{3u, 24u});  // the local N
    CHECK(at(4, 69) == std::pair{0u, 0u});   // value_type of decltype(v)
}

TEST_CASE("language server resolves a member after .. and after a dereference",
          "[language-server][types][hunt]") {
    const auto source = std::string{
        "W: type = { public n: int = 1; set: (inout this, k: int) = { n = k; } }\n"
        "twice: (w: W) -> int = 2;\n"
        "main: () = { w: W = (); p: *W = w&; w..set(5); p*.set(1); _ = p*.n + p*.twice() + w..twice(); }\n"};
    cppfrontier::language_server server;
    server.open_document({"file:///explicit-member.cpp2", 1, source});

    const auto at = [&](std::uint32_t column) {
        const auto definition = server.goto_definition("file:///explicit-member.cpp2", 1, {3, column});
        return definition.found ? std::pair{definition.span.begin.line, definition.span.begin.column}
                                : std::pair{0u, 0u};
    };
    CHECK(at(40) == std::pair{1u, 32u});  // set in w..set
    CHECK(at(51) == std::pair{1u, 32u});  // set in p*.set
    CHECK(at(66) == std::pair{1u, 13u});  // n in p*.n
    CHECK(at(73) == std::pair{2u, 1u});   // the function UFCS p*.twice() calls
    CHECK(at(86) == std::pair{0u, 0u});   // w..twice() calls only a member
}

TEST_CASE("language server resolves a member of a member, not of a local of its name",
          "[language-server][types][hunt]") {
    const auto source = std::string{
        "V: type = { public n: int = 1; }\n"
        "X: type = { public n: int = 2; }\n"
        "W: type = { public v: V = (); public q: *V; operator=: (out this, p: *V) = { q = p; } }\n"
        "main: () = { a: V = (); w: W = (a&); p: *W = w&; v: X = (); q: *X = v&; _ = w.v.n + p*.q*.n + w..v..n; }\n"};
    cppfrontier::language_server server;
    server.open_document({"file:///member-chain.cpp2", 1, source});

    const auto at = [&](std::uint32_t column) {
        const auto definition = server.goto_definition("file:///member-chain.cpp2", 1, {4, column});
        return definition.found ? std::pair{definition.span.begin.line, definition.span.begin.column}
                                : std::pair{0u, 0u};
    };
    CHECK(at(81) == std::pair{1u, 13u});  // n in w.v.n
    CHECK(at(91) == std::pair{1u, 13u});  // n in p*.q*.n
    CHECK(at(101) == std::pair{1u, 13u}); // n in w..v..n
}

TEST_CASE("language server resolves each qualifier however the name is written",
          "[language-server][symbols][hunt]") {
    const auto source = std::string{
        "N: namespace = { f: () -> int = 1; }\n"
        "__identifier__new: namespace = { k: int = 1; }\n"
        "main: () -> int = N :: f() + N/*c*/::f() + __identifier__new::k;\n"};
    cppfrontier::language_server server;
    server.open_document({"file:///qualifiers.cpp2", 1, source});
    const auto line = [&](std::uint32_t column) {
        const auto found = server.goto_definition("file:///qualifiers.cpp2", 1, {3, column});
        REQUIRE(found.found);
        return found.span.begin.line;
    };
    CHECK(line(19) == 1);  // N in `N :: f`
    CHECK(line(24) == 1);  // its f
    CHECK(line(30) == 1);  // N in `N/*c*/::f`
    CHECK(line(44) == 2);  // __identifier__new
    CHECK(line(63) == 2);  // its k
    const auto f = server.goto_definition("file:///qualifiers.cpp2", 1, {3, 24});
    CHECK(f.span.begin.column == 18);
    const auto n = server.goto_definition("file:///qualifiers.cpp2", 1, {3, 19});
    CHECK(n.span.begin.column == 1);
}

TEST_CASE("language server spans an interpolated name and skips passing words",
          "[language-server][symbols][hunt]") {
    const auto source = std::string{
        "f: (copy __identifier__copy: int) -> int = __identifier__copy;\n"
        "g: (x: int) -> std::string = \"(x )$\";\n"};
    cppfrontier::language_server server;
    server.open_document({"file:///words.cpp2", 1, source});
    CHECK_FALSE(server.goto_definition("file:///words.cpp2", 1, {1, 5}).found);
    CHECK(server.goto_definition("file:///words.cpp2", 1, {1, 45}).found);
    CHECK(server.goto_definition("file:///words.cpp2", 1, {2, 32}).found);
    CHECK_FALSE(server.goto_definition("file:///words.cpp2", 1, {2, 34}).found);
}

TEST_CASE("language server lists symbols in source order", "[language-server][symbols][hunt]") {
    cppfrontier::language_server server;
    const auto symbols = server.open_document({"file:///order.cpp2", 1,
        "f: () = {\n    g := :(c: int, d: int) = c + d;\n}\nh: () = { }\n"});
    auto names = std::vector<std::string>{};
    for (const auto& value : symbols.symbols) names.push_back(value.name);
    CHECK(names == std::vector<std::string>{"f", "g", "c", "d", "h"});
}

TEST_CASE("language server lists and resolves template parameters", "[language-server][symbols][hunt]") {
    cppfrontier::language_server server;
    const auto symbols = server.open_document({"file:///templates.cpp2", 1,
        "k: <U: type, V: int> (u: U) -> int = V;\n"
        "box: <T: type> type = { t: T = (); }\n"});
    auto names = std::vector<std::string>{};
    for (const auto& value : symbols.symbols) names.push_back(value.name);
    CHECK(names == std::vector<std::string>{"k", "U", "V", "u", "box", "T", "t"});
    const auto u = server.goto_definition("file:///templates.cpp2", 1, {1, 26});
    REQUIRE(u.found);
    CHECK(u.span.begin.column == 5);
    const auto v = server.goto_definition("file:///templates.cpp2", 1, {1, 38});
    REQUIRE(v.found);
    CHECK(v.span.begin.column == 14);
    const auto current = server.goto_definition("file:///templates.cpp2", 1, {2, 28});
    REQUIRE(current.found);
    CHECK(current.span.begin.column == 7);
}

TEST_CASE("language server resolves members of deduced objects and inspect bindings",
          "[language-server][types][hunt]") {
    const auto source = std::string{
        "pt: type = { public a: int = 1; get: (this) -> int = a; self: (this) -> pt = this;"
        " operator=: (out this) = { } operator=: (out this, that) = { a = that.a; } }\n"
        "f: () -> (a: int, b: int) = { a = 1; b = 2; }\n"
        "size: (x: pt) -> int = x.a;\n"
        "n: int = 5;\n"
        "main: () = {\n"
        "    o := pt(); q := f(); v: std::variant<int, double> = 3; p: std::pair<int, int> = (1, 2);\n"
        "    _ = o.a + o.get() + q.b + o.self().get() + o.self().size();\n"
        "    _ = inspect v -> int { is int as n = n + 1; is _ = n; };\n"
        "    _ = inspect p -> int { is (x, y) = x; is _ = 0; };\n"
        "}\n"};
    auto options = cppfrontier::translation_options{};
    cppfrontier::language_server server{options};
    server.open_document({"file:///deduced.cpp2", 1, source});
    REQUIRE(server.diagnostics("file:///deduced.cpp2", 1).empty());
    const auto at = [&](std::uint32_t line, std::uint32_t column) {
        const auto definition = server.goto_definition("file:///deduced.cpp2", 1, {line, column});
        return definition.found ? std::pair{definition.span.begin.line, definition.span.begin.column}
                                : std::pair{0u, 0u};
    };
    CHECK(at(7, 11) == std::pair{1u, 14u});  // a in o.a
    CHECK(at(7, 17) == std::pair{1u, 33u});  // get in o.get()
    CHECK(at(7, 27) == std::pair{2u, 19u});  // the named return b in q.b
    CHECK(at(7, 33) == std::pair{1u, 57u});  // self in o.self()
    CHECK(at(7, 40) == std::pair{1u, 33u});  // get in o.self().get()
    CHECK(at(7, 57) == std::pair{3u, 1u});   // the function UFCS o.self().size() calls
    CHECK(at(8, 42) == std::pair{8u, 38u});  // n that the alternative binds
    CHECK(at(8, 38) == std::pair{0u, 0u});   // the binding declares n
    CHECK(at(9, 40) == std::pair{9u, 32u});  // x that the destructuring binds
    CHECK(at(8, 56) == std::pair{4u, 1u});   // n outside the alternatives
}

TEST_CASE("language server resolves the members and UFCS calls of an interpolation",
          "[language-server][types][hunt]") {
    const auto source = std::string{
        "pt: type = { public a: int = 1; get: (this) -> int = a;"
        " operator=: (out this) = { } operator=: (out this, that) = { a = that.a; } }\n"
        "f: () -> (a: int, b: pt) = { a = 1; b = (); }\n"
        "size: (x: pt) -> int = x.a;\n"
        "main: () = {\n"
        "    o := pt(); q := f();\n"
        "    std::cout << \"\u00e9 (o.a)$ (o.get())$ (q.b.a)$ (o.size())$\";\n"
        "    l := :() = { std::cout << \"(o$.size())$\"; };\n"
        "}\n"};
    cppfrontier::language_server server;
    server.open_document({"file:///interpolated.cpp2", 1, source});
    REQUIRE(server.diagnostics("file:///interpolated.cpp2", 1).empty());
    const auto at = [&](std::uint32_t line, std::uint32_t column) {
        const auto definition =
            server.goto_definition("file:///interpolated.cpp2", 1, {line, column});
        return definition.found ? std::pair{definition.span.begin.line, definition.span.begin.column}
                                : std::pair{0u, 0u};
    };
    CHECK(at(6, 25) == std::pair{1u, 14u});  // a in (o.a)$
    CHECK(at(6, 32) == std::pair{1u, 33u});  // get in (o.get())$
    CHECK(at(6, 43) == std::pair{2u, 19u});  // the named return b in (q.b.a)$
    CHECK(at(6, 45) == std::pair{1u, 14u});  // a in (q.b.a)$
    CHECK(at(6, 52) == std::pair{3u, 1u});   // the function UFCS (o.size())$ calls
    CHECK(at(7, 36) == std::pair{3u, 1u});   // also in a function expression
}

TEST_CASE("language server resolves names after escapes in an interpolation",
          "[language-server][types][hunt]") {
    const auto source = std::string{
        "pt: type = { public a: int = 1; get: (this) -> int = a; }\n"
        "main: () = {\n"
        "    o := pt();\n"
        "    std::cout << \"(\\\"(o.get())$\\\")$ (\\\"\\\\\\\\\\\" + std::to_string(o.get()))$\";\n"
        "    std::cout << \"(\\\"(\\\\\\\"(o.a)$\\\\\\\")$\\\")$\";\n"
        "}\n"};
    cppfrontier::language_server server;
    server.open_document({"file:///escaped.cpp2", 1, source});
    REQUIRE(server.diagnostics("file:///escaped.cpp2", 1).empty());
    const auto at = [&](std::uint32_t line, std::uint32_t column) {
        const auto definition =
            server.goto_definition("file:///escaped.cpp2", 1, {line, column});
        return definition.found ? std::pair{definition.span.begin.line, definition.span.begin.column}
                                : std::pair{0u, 0u};
    };
    CHECK(at(4, 25) == std::pair{1u, 33u});  // get in a string in an interpolation
    CHECK(at(4, 66) == std::pair{1u, 33u});  // get after an escaped string
    CHECK(at(5, 30) == std::pair{1u, 14u});  // a in a string nested twice
}

TEST_CASE("language server finds the names a for-comprehension binds", "[language-server][hunt]") {
    const auto source = std::string{
        "n: int = 5;\n"
        "main: () = {\n"
        "    w: std::vector<int> = (1, 2);\n"
        "    _ = (for w do (n) yield n + 1);\n"
        "    _ = n;\n"
        "}\n"};
    auto options = cppfrontier::translation_options{};
    REQUIRE(options.experiments.enable("comprehension"));
    cppfrontier::language_server server{options};
    server.open_document({"file:///comprehension.cpp2", 1, source});
    REQUIRE(server.diagnostics("file:///comprehension.cpp2", 1).empty());
    const auto at = [&](std::uint32_t line, std::uint32_t column) {
        const auto definition = server.goto_definition("file:///comprehension.cpp2", 1, {line, column});
        return definition.found ? std::pair{definition.span.begin.line, definition.span.begin.column}
                                : std::pair{0u, 0u};
    };
    CHECK(at(4, 29) == std::pair{4u, 20u});  // n that the comprehension binds
    CHECK(at(4, 20) == std::pair{0u, 0u});   // the binding declares n
    CHECK(at(5, 9) == std::pair{1u, 1u});    // n outside it
}

TEST_CASE("language server reports an invalidated borrow by default", "[language-server][invalidated-view]") {
    cppfrontier::language_server server;
    server.open_document({"file:///grow.cpp2", 1,
                          "main: () = {\n    v: std::vector<int> = (1, 2);\n    p := v[0]&;\n    v.push_back(3);\n"
                          "    std::cout << p*;\n}\n"});
    server.check_document("file:///grow.cpp2");
    const auto diagnostics = server.diagnostics("file:///grow.cpp2", 1);
    CHECK(std::ranges::any_of(diagnostics, [](const auto& issue) {
        return issue.code == "invalidated-view" && issue.span.begin.line == 5;
    }));
}

TEST_CASE("language server reports an escaping store by default", "[language-server][escaping-store]") {
    cppfrontier::language_server server;
    server.open_document({"file:///keep.cpp2", 1,
                          "keep: (inout v: std::vector<*int>) = {\n    x: int = 1;\n    v.push_back(x&);\n}\n"
                          "main: () = { }\n"});
    server.check_document("file:///keep.cpp2");
    const auto diagnostics = server.diagnostics("file:///keep.cpp2", 1);
    CHECK(std::ranges::any_of(diagnostics, [](const auto& issue) {
        return issue.code == "escaping-borrow" && issue.span.begin.line == 3;
    }));
}

TEST_CASE("language server spans the whole expression a literal or temporary diagnostic names",
          "[language-server][hunt]") {
    const auto source = std::string{
        "mk: () -> std::string = \"a\";\n"
        "main: () = {\n"
        "    x := 1;\n"
        "    _ = i8(-129);\n"
        "    _ = (301).u8();\n"
        "    s: std::string_view = \"(x)$\";\n"
        "}\n"};
    cppfrontier::language_server server;
    server.open_document({"file:///spans.cpp2", 1, source});
    auto spans = std::vector<std::pair<std::string, cppfrontier::source_span>>{};
    for (const auto& issue : server.diagnostics("file:///spans.cpp2", 1)) {
        spans.emplace_back(issue.code, issue.span);
    }
    // The narrowings and the temporary are reported by the typed checks,
    // after Clang's check of a translation without errors.
    server.open_document({"file:///narrowing.cpp2", 1,
                          "mk: () -> std::string = \"a\";\nmain: () = {\n    x: std::string_view = mk();\n"
                          "    _ = i8(-129);\n    _ = (301).u8();\n    _ = x;\n}\n"});
    server.check_document("file:///narrowing.cpp2");
    for (const auto& issue : server.diagnostics("file:///narrowing.cpp2", 1)) spans.emplace_back(issue.code, issue.span);
    const auto expected = std::vector<std::pair<std::string, cppfrontier::source_span>>{
        {"dangling-view", {{3, 27}, {3, 31}}},
        {"narrowing-assignment", {{4, 12}, {4, 16}}},
        {"narrowing-assignment", {{5, 9}, {5, 14}}},
        {"interpolation-lifetime", {{6, 27}, {6, 33}}}};
    REQUIRE(spans.size() == expected.size());
    for (const auto& [code, span] : expected) {
        CAPTURE(code, span.begin.line);
        const auto found = std::ranges::find_if(spans, [&](const auto& value) {
            return value.first == code && value.second.begin.line == span.begin.line;
        });
        REQUIRE(found != spans.end());
        CHECK(found->second.begin.column == span.begin.column);
        CHECK(found->second.end.line == span.end.line);
        CHECK(found->second.end.column == span.end.column);
    }
}

TEST_CASE("language server spans the token an inout-last-use or Cpp1 line diagnostic names",
          "[language-server][hunt]") {
    // Flow diagnostics are not reported in a file with Cpp1 line errors.
    const auto sources = std::array<std::string, 2>{
        "f: (inout x: int) = { x++; }\n"
        "g: () = { n: int = 1; f(n); }\n",
        "\n\n"
        "int b = 2; gg: () -> int = 2;\n"
        "static\n"
        "h: () = { }\n"
        "template <typename T>\n"
        "k: () = { }\n"};
    cppfrontier::language_server server;
    auto spans = std::vector<std::pair<std::string, cppfrontier::source_span>>{};
    for (const auto& source : sources) {
        server.open_document({"file:///tokens.cpp2", 1, source});
        for (const auto& issue : server.diagnostics("file:///tokens.cpp2", 1)) {
            spans.emplace_back(issue.code, issue.span);
        }
    }
    const auto expected = std::vector<std::pair<std::string, cppfrontier::source_span>>{
        {"inout-last-use", {{2, 25}, {2, 26}}},
        {"cpp2-after-cpp1", {{3, 12}, {3, 14}}},
        {"cpp1-specifier", {{4, 1}, {4, 7}}},
        {"cpp1-specifier", {{6, 1}, {6, 9}}}};
    for (const auto& [code, span] : expected) {
        CAPTURE(code, span.begin.line);
        const auto found = std::ranges::find_if(spans, [&](const auto& value) {
            return value.first == code && value.second.begin.line == span.begin.line;
        });
        REQUIRE(found != spans.end());
        CHECK(found->second.begin.column == span.begin.column);
        CHECK(found->second.end.line == span.end.line);
        CHECK(found->second.end.column == span.end.column);
    }
}

TEST_CASE("language server finds a named return of a header's function in the header",
          "[language-server][headers][hunt]") {
    cppfrontier::language_server server;
    server.open_document({"file:///cppfrontier-no-such-directory/h.h2", 1,
                          "// h\nN: namespace = { make: () -> (p: int, n: int) = { p = 0; n = 1; } }\n"});
    const auto main = std::string{"file:///cppfrontier-no-such-directory/main.cpp2"};
    server.open_document({main, 1, "#include \"h.h2\"\n"
                                   "main: () -> int = { r := N::make(); return r.n + N::make().p; }\n"});
    CHECK(server.diagnostics(main, 1).empty());
    for (const auto& [column, header_column] : {std::pair{46, 39}, std::pair{60, 31}}) {
        const auto found = server.goto_definition(main, 1, {2, static_cast<std::uint32_t>(column)});
        REQUIRE(found.found);
        CHECK(found.path == "/cppfrontier-no-such-directory/h.h2");
        CHECK(found.uri == "file:///cppfrontier-no-such-directory/h.h2");
        CHECK(found.span.begin.line == 2);
        CHECK(found.span.begin.column == static_cast<std::uint32_t>(header_column));
    }
}

TEST_CASE("language server answers with the open header whose text it read",
          "[language-server][headers][hunt]") {
    cppfrontier::language_server server;
    // Two documents at one path: the translation reads the first.
    const auto first = std::string{"file:///cppfrontier-no-such-directory/./h.h2"};
    server.open_document({"file:///cppfrontier-no-such-directory/h.h2", 1, "h: () -> int = 1;\n"});
    server.open_document({first, 1, "\n\nh: () -> int = 2;\n"});
    const auto main = std::string{"file:///cppfrontier-no-such-directory/main.cpp2"};
    server.open_document({main, 1, "#include \"h.h2\"\nmain: () -> int = h();\n"});
    const auto found = server.goto_definition(main, 1, {2, 19});
    REQUIRE(found.found);
    CHECK(found.uri == first);
    CHECK(found.span.begin.line == 3);
}

TEST_CASE("language server describes what Clang binds a name to", "[language-server][facts]") {
    const auto source = std::string{
        "pt: type = { public a: int = 1; get: (this) -> int = a; }\n"
        "show: <T> (x: T) -> T = x;\n"
        "main: () = {\n"
        "    o: pt = ();\n"
        "    _ = o.get() + o.a + show(1);\n"
        "    _ = show(2.0);\n"
        "}\n"};
    cppfrontier::language_server server;
    server.open_document({"file:///hover.cpp2", 1, source});
    REQUIRE(server.diagnostics("file:///hover.cpp2", 1).empty());
    const auto hover = [&](std::uint32_t line, std::uint32_t column) {
        return server.hover("file:///hover.cpp2", 1, {line, column}).text;
    };
    CHECK(hover(5, 11) == "pt::get: () -> int");  // the call of get
    CHECK(hover(5, 21) == "pt::a: int");
    CHECK(hover(5, 9) == "o: pt");
    CHECK(hover(5, 26) == "show: (in const int) -> int");
    // A name of a template, in each instantiation.
    CHECK(hover(2, 25) == "x\nin show<int>: x: const int\nin show<double>: x: const double");
    CHECK_FALSE(server.hover("file:///hover.cpp2", 1, {3, 13}).found);
    CHECK_FALSE(server.hover("file:///hover.cpp2", 2, {5, 21}).found);

    const auto references = [&](std::uint32_t line, std::uint32_t column, bool declaration) {
        auto result = std::vector<std::pair<std::uint32_t, std::uint32_t>>{};
        for (const auto& value : server.references("file:///hover.cpp2", 1, {line, column}, declaration)) {
            CHECK(value.uri == "file:///hover.cpp2");
            result.emplace_back(value.span.begin.line, value.span.begin.column);
        }
        return result;
    };
    using positions = std::vector<std::pair<std::uint32_t, std::uint32_t>>;
    CHECK(references(5, 21, true) == positions{{1, 14}, {1, 54}, {5, 21}});
    CHECK(references(5, 21, false) == positions{{1, 54}, {5, 21}});
    CHECK(references(5, 9, true) == positions{{4, 5}, {5, 9}, {5, 19}});
    CHECK(references(5, 9, false) == positions{{5, 9}, {5, 19}});
    // A call, at the name it calls.
    CHECK(references(6, 10, false) == positions{{5, 25}, {6, 9}});
    CHECK(references(5, 12, false) == positions{{5, 11}});
}

TEST_CASE("language server reports Clang's diagnostics after a check", "[language-server][facts]") {
    // Blank lines keep the declarations an edit checks under a quarter of
    // the lines, which a check of only some bodies is made for.
    const auto blank = std::string(12, '\n');
    const auto source = std::string{
        "f: () -> int = { x: int = 1; return x; }\n"
        "g: () -> int = { s: std::string = \"a\"; return s; }\n"
        "main: () -> int = f() + g();\n"} + blank;
    cppfrontier::language_server server;
    server.translate_document({"file:///checked.cpp2", 1, source});
    CHECK(server.check_pending("file:///checked.cpp2"));
    CHECK(server.diagnostics("file:///checked.cpp2", 1).empty());
    CHECK(server.check_document("file:///checked.cpp2") == std::vector<std::string>{"file:///checked.cpp2"});
    CHECK_FALSE(server.check_pending("file:///checked.cpp2"));
    auto diagnostics = server.diagnostics("file:///checked.cpp2", 1);
    REQUIRE(diagnostics.size() == 1);
    CHECK(diagnostics[0].span.begin.line == 2);
    CHECK(diagnostics[0].severity == cppfrontier::diagnostic_severity::error);

    // An edit of f's body: g's error moves down with the lines, and stands
    // until a check parses f's body, which has an error of its own, and those
    // of the declarations that depend on its line.
    server.translate_document({"file:///checked.cpp2", 2, "\n" + std::string{
        "f: () -> int = { x: int = 1; return x.size(); }\n"
        "g: () -> int = { s: std::string = \"a\"; return s; }\n"
        "main: () -> int = f() + g();\n"} + blank});
    diagnostics = server.diagnostics("file:///checked.cpp2", 2);
    REQUIRE(diagnostics.size() == 1);
    CHECK(diagnostics[0].span.begin.line == 3);
    server.check_document("file:///checked.cpp2");
    CHECK(server.recheck_pending("file:///checked.cpp2"));
    diagnostics = server.diagnostics("file:///checked.cpp2", 2);
    REQUIRE(diagnostics.size() == 2);
    CHECK(diagnostics[0].span.begin.line == 2);
    CHECK(diagnostics[1].span.begin.line == 3);
    CHECK(server.hover("file:///checked.cpp2", 2, {2, 37}).text == "x: int");
    CHECK(server.hover("file:///checked.cpp2", 2, {3, 47}).text == "s: std::string");
    server.recheck_document("file:///checked.cpp2");
    CHECK_FALSE(server.recheck_pending("file:///checked.cpp2"));
    CHECK(server.diagnostics("file:///checked.cpp2", 2).size() == 2);
    CHECK(server.memory("file:///checked.cpp2") > 0);

    // An error the translator finds publishes no check.
    server.translate_document({"file:///checked.cpp2", 3, "f: () -> int = ;\n"});
    CHECK_FALSE(server.check_pending("file:///checked.cpp2"));
    CHECK_FALSE(server.hover("file:///checked.cpp2", 3, {1, 1}).found);
}

// As the command line, a check parses again with a last use unmoved, or a
// function expression `mutable`, that the first parse finds must be.
TEST_CASE("language server checks a document through the decision round", "[language-server][decision-round]") {
    const auto blank = std::string(40, '\n');
    const auto text = [&](const std::string& before, const std::string& body) {
        return before + "other: () = { std::cout << \"other\"; }\nmain: () = {\n" + body + "}\n" + blank;
    };
    const auto advance = std::string{"    v: std::vector<int> = (1, 2);\n    it := v.begin();\n    std::advance(it, 1);\n"};
    const auto counter = std::string{"    n: std::atomic<int> = 0;\n    f := :() = { _ = n&$*.fetch_add(1); };\n    f();\n"
                                     "    q: std::queue<int> = ();\n    g := :() = { q$.push(1); };\n    g();\n"};
    const auto uri = std::string{"file:///decided.cpp2"};
    cppfrontier::language_server server;
    auto version = std::uint64_t{0};
    const auto codes = [&](const std::string& source, bool partial) {
        server.translate_document({uri, ++version, source});
        server.check_document(uri);
        CHECK(server.recheck_pending(uri) == partial);
        auto result = std::vector<std::string>{};
        for (const auto& value : server.diagnostics(uri, version)) {
            result.push_back(std::to_string(value.span.begin.line) + " " + value.code + " " + value.message);
        }
        return result;
    };
    using none = std::vector<std::string>;
    CHECK(codes(text("", advance), false) == none{});
    CHECK(codes(text("", counter), true) == none{});
    server.recheck_document(uri);
    CHECK(server.diagnostics(uri, version).empty());
    // After the declarations' preamble, and with its lines moved.
    server.prepare_document(uri);
    server.finish_preparing(uri);
    CHECK(codes(text("", advance), true) == none{});
    CHECK(codes(text("\n", advance + "    std::cout << \"moved\";\n"), true) == none{});
    // An error that no round resolves is reported once, at its own line.
    const auto errors = codes(text("\n", advance + "    s: std::string = \"a\";\n    i: int = s;\n    std::cout << i;\n"), true);
    REQUIRE(errors.size() == 1);
    CHECK(errors[0].starts_with("8 "));
    server.recheck_document(uri);
    CHECK(server.diagnostics(uri, version).size() == 1);
}

TEST_CASE("language server checks a document whose first conditional follows a comment on its line",
          "[language-server][preamble]") {
    cppfrontier::language_server server;
    server.translate_document({"file:///conditional.cpp2", 1,
                               "#include <iostream>\n/* one */ #ifdef NOT_DEFINED\nvalue: () -> int = 1;\n#else\n"
                               "value: () -> int = 2;\n#endif\nmain: () = { std::cout << value(); }\n"});
    server.check_document("file:///conditional.cpp2");
    CHECK(server.diagnostics("file:///conditional.cpp2", 1).empty());
}

TEST_CASE("language server checks an included header through the decision round",
          "[language-server][headers][decision-round]") {
    const auto root = test_support::scratch_dir("cppfrontier-language-server-header-decided");
    const auto decided = std::string{"h: () -> int = {\n    v: std::vector<int> = (1, 2);\n    it := v.begin();\n"
                                     "    std::advance(it, 1);\n    return 0;\n}\n"};
    test_support::write_file(root / "h.h2", decided);
    const auto main = "file://" + (root / "main.cpp2").string();
    const auto header = "file://" + std::filesystem::canonical(root / "h.h2").string();
    cppfrontier::language_server server;
    const auto text = [](const std::string& result) {
        return "#include \"h.h2\"\nmain: () -> int = h() + " + result + ";\nother: () -> int = 1;\n" + std::string(12, '\n');
    };
    const auto clean = [&](std::uint64_t version) {
        return server.diagnostics(main, version).empty() && server.diagnostics(header, 0).empty();
    };
    server.translate_document({main, 1, text("1")});
    server.check_document(main);
    CHECK(clean(1));
    CHECK(server.goto_definition(main, 1, {2, 19}).uri == header);
    // An edit is checked after the preamble of the header as decided, and
    // stays so once a whole check is made or stopped.
    server.prepare_document(main);
    server.finish_preparing(main);
    server.translate_document({main, 2, text("2")});
    server.check_document(main);
    CHECK(server.recheck_pending(main));
    CHECK(server.last_preamble(main) == cppfrontier::check_preamble::declarations);
    CHECK(clean(2));
    server.recheck_document(main, [] { return true; });
    CHECK(server.recheck_pending(main));
    server.recheck_document(main);
    CHECK(clean(2));
    server.translate_document({main, 3, text("3")});
    server.check_document(main);
    CHECK(server.recheck_pending(main));
    CHECK(server.last_preamble(main) == cppfrontier::check_preamble::declarations);
    CHECK(clean(3));
    // A changed header is decided afresh.
    test_support::write_file(root / "h.h2", "h: () -> int = {\n    s: std::string = \"a\";\n    return s;\n}\n");
    server.translate_document({main, 4, text("4")});
    server.check_document(main);
    CHECK(server.diagnostics(main, 4).empty());
    CHECK(server.diagnostics(header, 0).size() == 1);
    test_support::write_file(root / "h.h2", decided);
    server.translate_document({main, 5, text("5")});
    server.check_document(main);
    CHECK(clean(5));
    // The header open as a document is checked as one.
    server.translate_document({header, 1, test_support::read_file(root / "h.h2")});
    server.check_document(header);
    CHECK(server.diagnostics(header, 1).empty());
}

TEST_CASE("language server translates a header again when one that it includes changes",
          "[language-server][headers]") {
    const auto root = test_support::scratch_dir("cppfrontier-language-server-nested-header");
    // How the call is lowered depends on the parameter that the nested header declares.
    const auto by_value = std::string{"f: (x: int) = { _ = x; }\n"};
    const auto by_out = std::string{"f: (out x: int) = { x = 2; }\n"};
    test_support::write_file(root / "inner.h2", by_value);
    test_support::write_file(root / "outer.h2",
                             "#include \"inner.h2\"\ng: () -> int = { v: int = 1; f(v); return v; }\n");
    const auto main = "file://" + (root / "main.cpp2").string();
    const auto outer = "file://" + std::filesystem::canonical(root / "outer.h2").string();
    const auto inner = "file://" + std::filesystem::canonical(root / "inner.h2").string();
    const auto text = std::string{"#include \"outer.h2\"\nmain: () -> int = g();\n"};
    cppfrontier::language_server server;
    const auto clean = [&](std::uint64_t version) {
        server.translate_document({main, version, text});
        server.check_document(main);
        return server.diagnostics(main, version).empty() && server.diagnostics(outer, 0).empty();
    };
    CHECK(clean(1));
    SECTION("saved") {
        test_support::write_file(root / "inner.h2", by_out);
        CHECK(clean(2));
        test_support::write_file(root / "inner.h2", by_value);
        CHECK(clean(3));
    }
    SECTION("open with unsaved text") {
        server.translate_document({inner, 1, by_out});
        CHECK(clean(2));
        server.translate_document({inner, 2, by_value});
        CHECK(clean(3));
    }
}

TEST_CASE("language server parses an edited generic function's body on a partial check",
          "[language-server][facts]") {
    cppfrontier::language_server server;
    // Blank lines keep the declarations the edit checks under a quarter of the lines.
    const auto blank = std::string(8, '\n');
    server.translate_document({"file:///generic.cpp2", 1, "g: (x) -> int = x;\nmain: () -> int = g(1);\n" + blank});
    server.check_document("file:///generic.cpp2");
    CHECK(server.diagnostics("file:///generic.cpp2", 1).empty());
    server.translate_document({"file:///generic.cpp2", 2,
                               "g: (x) -> int = { s: std::string = \"a\"; return s; }\nmain: () -> int = g(1);\n" +
                                   blank});
    server.check_document("file:///generic.cpp2");
    CHECK(server.recheck_pending("file:///generic.cpp2"));
    const auto diagnostics = server.diagnostics("file:///generic.cpp2", 2);
    REQUIRE(diagnostics.size() == 1);
    CHECK(diagnostics[0].span.begin.line == 1);
}

TEST_CASE("language server reports the typed checks of an included header in the header",
          "[language-server][headers]") {
    const auto root = test_support::scratch_dir("cppfrontier-language-server-header-typed");
    test_support::write_file(root / "h.h2", "h: () -> std::size_t = {\n    s: std::string = \"a\";\n"
                                            "    v: std::string_view = s + \"b\";\n    return v.size();\n}\n");
    const auto main = "file://" + (root / "main.cpp2").string();
    const auto header = "file://" + std::filesystem::canonical(root / "h.h2").string();
    cppfrontier::language_server server;
    server.translate_document({main, 1, "#include \"h.h2\"\nmain: () = { _ = h(); }\n"});
    CHECK(server.check_document(main) == std::vector<std::string>{main, header});
    CHECK(server.diagnostics(main, 1).empty());
    const auto diagnostics = server.diagnostics(header, 0);
    REQUIRE(diagnostics.size() == 1);
    CHECK(diagnostics[0].code == "dangling-view");
    CHECK(diagnostics[0].span.begin.line == 3);
    // The header open as a document reports it too, once.
    server.translate_document({header, 1, test_support::read_file(root / "h.h2")});
    server.check_document(header);
    const auto own = server.diagnostics(header, 1);
    REQUIRE(own.size() == 1);
    CHECK(own[0].code == "dangling-view");
}

TEST_CASE("language server follows a header's callee into what its result refers into on a partial check",
          "[language-server][headers][dangling-view]") {
    const auto root = test_support::scratch_dir("cppfrontier-language-server-header-callee");
    test_support::write_file(root / "lib.h2",
                             "mks: () -> std::string = \"a string long enough to live on the heap\";\n"
                             "word: (s: std::string) -> std::string_view = s;\n"
                             "view_of: (x) -> std::string_view = x;\n");
    const auto main = "file://" + (root / "main.cpp2").string();
    // A header included first is read from the preamble; one included after
    // a declaration is parsed with the document.
    auto first = true;
    SECTION("in the preamble") { first = true; }
    SECTION("after a declaration") { first = false; }
    const auto text = [&](const std::string& statements) {
        const auto show = std::string{"show: (v: std::string_view) = { std::cout << v; }\n"};
        const auto include = std::string{"#include \"lib.h2\"\n"};
        return (first ? include + show : show + include) + "main: () = {\n    s := mks();\n" + statements + "}\n";
    };
    cppfrontier::language_server server;
    server.translate_document({main, 1, text("    show(word(s));\n")});
    server.check_document(main);
    CHECK_FALSE(server.recheck_pending(main));
    CHECK(server.diagnostics(main, 1).empty());
    // An edit of main's body parses only that body.
    server.translate_document({main, 2, text("    v: std::string_view = word(mks());\n"
                                             "    w: std::string_view = view_of(mks());\n    show(v);\n    show(w);\n")});
    server.check_document(main);
    CHECK(server.recheck_pending(main));
    const auto diagnostics = server.diagnostics(main, 2);
    REQUIRE(diagnostics.size() == 2);
    CHECK(diagnostics[0].code == "dangling-view");
    CHECK(diagnostics[0].span.begin == cppfrontier::source_position{5, 32});
    CHECK(diagnostics[1].code == "dangling-view");
    CHECK(diagnostics[1].span.begin == cppfrontier::source_position{6, 35});
    server.recheck_document(main);
    CHECK(server.diagnostics(main, 2).size() == 2);
}

// A `.h2` document's translation is checked as `x.h`, a header, where
// `#pragma once` is no mistake.
TEST_CASE("language server checks a .h2 document without the warning of its #pragma once",
          "[language-server][headers]") {
    const auto root = test_support::scratch_dir("cppfrontier-language-server-pragma-once");
    const auto header = "file://" + (root / "h.h2").string();
    cppfrontier::language_server server;
    server.translate_document({header, 1, "#pragma once\nh: () -> int = 1;\n"});
    server.check_document(header);
    CHECK(server.diagnostics(header, 1).empty());
}

TEST_CASE("language server places Clang's diagnostics in a header in the header",
          "[language-server][facts][headers]") {
    const auto root = test_support::scratch_dir("cppfrontier-language-server-header-diagnostics");
    test_support::write_file(root / "h.h2", "h: () -> int = {\n    s: std::string = \"a\";\n    return s;\n}\n");
    const auto main = "file://" + (root / "main.cpp2").string();
    const auto header = "file://" + std::filesystem::canonical(root / "h.h2").string();
    cppfrontier::language_server server;
    server.translate_document({main, 1, "#include \"h.h2\"\nmain: () -> int = h();\n"});
    const auto changed = server.check_document(main);
    CHECK(changed == std::vector<std::string>{main, header});
    CHECK(server.diagnostics(main, 1).empty());
    auto diagnostics = server.diagnostics(header, 0);
    REQUIRE(diagnostics.size() == 1);
    CHECK(diagnostics[0].span.begin.line == 3);
    // Go to definition answers with the header's declaration.
    const auto definition = server.goto_definition(main, 1, {2, 19});
    CHECK(definition.uri == header);
    CHECK(definition.span.begin == cppfrontier::source_position{1, 1});
    CHECK(server.close_document(main) == std::vector<std::string>{header});
    CHECK(server.diagnostics(header, 0).empty());
}

// After an edit of a body, a check parses it after the declarations'
// preamble, which holds the text before the first function definition; it
// finds what a whole check of the same text finds, notes in the
// declarations included.
TEST_CASE("language server checks an edited body as a whole check does", "[language-server][preamble]") {
    const auto text = [](const std::string& body) {
        return "counter: type = {\n"
               "    public count: int = 0;\n"
               "    add: (inout this, n: int) = { count += n; }\n"
               "    names: std::vector<std::string> = ();\n"
               "}\n"
               "twice: (x: int) -> int = x * 2;\n"
               "run: () -> int = {\n"
               "    c: counter = ();\n" +
               body +
               "    return c.count;\n"
               "}\n"
               "main: () -> int = run() + twice(1);\n";
    };
    const auto diagnostics = [](const cppfrontier::language_server& server, const std::string& uri,
                                std::uint64_t version) {
        auto result = std::vector<std::string>{};
        for (const auto& value : server.diagnostics(uri, version)) {
            auto line = std::to_string(value.span.begin.line) + ":" + std::to_string(value.span.begin.column) + " " +
                        value.code + " " + value.message;
            for (const auto& note : value.notes) {
                line += " | " + std::to_string(note.span.begin.line) + ":" + std::to_string(note.span.begin.column) +
                        " " + note.message;
            }
            result.push_back(std::move(line));
        }
        return result;
    };
    const auto uri = std::string{"file:///edited.cpp2"};
    cppfrontier::language_server server;
    server.translate_document({uri, 1, text("    c.add(1);\n")});
    server.check_document(uri);
    REQUIRE(server.diagnostics(uri, 1).empty());
    CHECK(server.prepare_pending(uri));
    server.prepare_document(uri);
    CHECK_FALSE(server.prepare_pending(uri));
    auto version = std::uint64_t{1};
    for (const auto* body : {"    c.add(2);\n", "    c.add(\"two\");\n", "    c.add(2); _ = twice(\"x\");\n",
                             "    c.names.push_back(3);\n", "    c.add(3);\n"}) {
        ++version;
        server.translate_document({uri, version, text(body)});
        server.check_document(uri);
        cppfrontier::language_server whole;
        whole.translate_document({uri, 1, text(body)});
        whole.check_document(uri);
        INFO(body);
        CHECK(diagnostics(server, uri, version) == diagnostics(whole, uri, 1));
        for (std::uint32_t column = 1; column <= 30; ++column) {
            CHECK(server.hover(uri, version, {9, column}).text == whole.hover(uri, 1, {9, column}).text);
        }
        // A whole check that stops changes nothing.
        CHECK(server.recheck_document(uri, [] { return true; }).empty());
        CHECK(server.recheck_pending(uri));
        CHECK(diagnostics(server, uri, version) == diagnostics(whole, uri, 1));
        // A whole check after the preamble's declarations too.
        server.recheck_document(uri);
        CHECK(diagnostics(server, uri, version) == diagnostics(whole, uri, 1));
        for (std::uint32_t line = 1; line <= 6; ++line) {
            for (std::uint32_t column = 1; column <= 40; ++column) {
                CHECK(server.hover(uri, version, {line, column}).text == whole.hover(uri, 1, {line, column}).text);
            }
        }
    }
}

namespace {

// What a check of `text` placed: its diagnostics with their notes, and the
// hover and definition at the start of each word.
auto checked_places(const cppfrontier::language_server& server, const std::string& uri, std::uint64_t version,
                    const std::string& text) -> std::vector<std::string> {
    const auto at = [](cppfrontier::source_span span) {
        return std::to_string(span.begin.line) + ":" + std::to_string(span.begin.column) + "-" +
               std::to_string(span.end.line) + ":" + std::to_string(span.end.column);
    };
    auto result = std::vector<std::string>{};
    for (const auto& value : server.diagnostics(uri, version)) {
        auto line = at(value.span) + " " + value.code + " " + value.message;
        for (const auto& note : value.notes) line += " | " + at(note.span) + " " + note.message;
        result.push_back(std::move(line));
    }
    auto position = cppfrontier::source_position{1, 1};
    for (auto index = std::size_t{0}; index < text.size(); ++index) {
        const auto word = [](char value) { return std::isalnum(static_cast<unsigned char>(value)) != 0 || value == '_'; };
        if (word(text[index]) && (index == 0 || !word(text[index - 1]))) {
            const auto hover = server.hover(uri, version, position);
            const auto definition = server.goto_definition(uri, version, position);
            result.push_back(std::to_string(position.line) + ":" + std::to_string(position.column) + " " +
                             (hover.found ? at(hover.span) + " " + hover.text : "-") + " " +
                             (definition.found ? at(definition.span) : "-"));
        }
        if (text[index] == '\n') position = {position.line + 1, 1};
        else ++position.column;
    }
    return result;
}

auto whole_check_places(const std::string& uri, const std::string& text) -> std::vector<std::string> {
    cppfrontier::language_server whole;
    whole.translate_document({uri, 1, text});
    whole.check_document(uri);
    return checked_places(whole, uri, 1, text);
}

auto counter_program(std::size_t above, bool enter, const std::string& body) -> std::string {
    return std::string(above, '\n') +
           "counter: type = {\n"
           "    public count: int = 0;\n"
           "    add: (inout this, n: int) = {\n"
           "        count += n;\n" +
           (enter ? "\n" : "") +
           "    }\n"
           "    names: std::vector<std::string> = ();\n"
           "}\n"
           "twice: (x: int) -> int = x * 2;\n"
           "run: () -> int = {\n"
           "    c: counter = ();\n" +
           body +
           "    return c.count;\n"
           "}\n"
           "main: () -> int = run() + twice(1);\n";
}

}

// An edit that moves the lines of the declarations, as a line inserted above
// them or in a member function's body does, leaves the declarations'
// preamble in use: a check parses its text and places its lines where the
// edited text has them.
TEST_CASE("language server reuses the declarations' preamble after an edit moves their lines",
          "[language-server][preamble]") {
    using cppfrontier::check_preamble;
    const auto uri = std::string{"file:///moved.cpp2"};
    cppfrontier::language_server server;
    server.translate_document({uri, 1, counter_program(0, false, "    c.add(1);\n")});
    server.check_document(uri);
    server.prepare_document(uri);
    server.finish_preparing(uri);
    auto version = std::uint64_t{1};
    struct edit final {
        std::size_t above;
        bool enter;
        const char* body;
        check_preamble preamble;
    };
    // Each edit changes one place, as typing does, or several at once.
    const auto* const errors = "    c.names.push_back(3); _ = twice(\"x\");\n";
    for (const auto& [above, enter, body, preamble] : {
             edit{1, false, "    c.add(1);\n", check_preamble::moved_declarations},
             edit{1, false, "    c.add(\"two\");\n", check_preamble::moved_declarations},
             edit{1, true, "    c.add(\"two\");\n", check_preamble::moved_declarations},
             edit{1, true, errors, check_preamble::moved_declarations},
             edit{3, true, errors, check_preamble::moved_declarations},
             edit{0, true, errors, check_preamble::moved_declarations},
             edit{0, false, errors, check_preamble::declarations},
             edit{0, false, "    c.add(3);\n", check_preamble::declarations},
             edit{2, false, "    c.add(\"two\");\n", check_preamble::moved_declarations},
             edit{1, true, errors, check_preamble::moved_declarations},
             edit{0, false, "    c.add(4);\n", check_preamble::declarations}}) {
        const auto text = counter_program(above, enter, body);
        INFO(text);
        server.translate_document({uri, ++version, text});
        server.check_document(uri);
        CHECK(server.last_preamble(uri) == preamble);
        const auto whole = whole_check_places(uri, text);
        CHECK(checked_places(server, uri, version, text) == whole);
        server.recheck_document(uri);
        CHECK(server.last_preamble(uri) == preamble);
        CHECK(checked_places(server, uri, version, text) == whole);
        // The preamble serves the moved text: there is none to build.
        CHECK_FALSE(server.prepare_pending(uri));
    }
}

// One edit that moves the declarations' lines and changes a body keeps the
// facts of the lines between the changes, which it moves, and checks again
// the smallest declaration around each changed line. An edit of more than
// 256 lines is checked whole.
TEST_CASE("language server checks an edit that moves lines and changes a body",
          "[language-server]") {
    using cppfrontier::check_preamble;
    const auto uri = std::string{"file:///changes.cpp2"};
    cppfrontier::language_server server;
    server.translate_document({uri, 1, counter_program(0, false, "    c.add(1);\n")});
    server.check_document(uri);
    auto version = std::uint64_t{1};
    struct edit final {
        std::size_t above;
        bool enter;
        const char* body;
    };
    for (const auto& [above, enter, body] : {edit{1, false, "    c.add(\"two\");\n"},
                                             edit{0, true, "    c.add(2);\n"},
                                             edit{2, false, "    c.names.push_back(3);\n"},
                                             edit{1, true, "    c.add(3);\n"},
                                             edit{300, false, "    c.add(5);\n"}}) {
        const auto text = counter_program(above, enter, body);
        INFO(text);
        server.translate_document({uri, ++version, text});
        server.check_document(uri);
        CHECK(server.last_preamble(uri) == check_preamble::directives);
        CHECK(checked_places(server, uri, version, text) == whole_check_places(uri, text));
    }
    // One range of changed lines that ends one member and holds another.
    auto text = counter_program(0, true, "    c.add(4);\n");
    const auto from = std::string{"    }\n    names: std::vector<std::string> = ();\n"};
    text.replace(text.find(from), from.size(), "    } // add\n    names: std::vector<int> = ();\n");
    INFO(text);
    server.translate_document({uri, ++version, text});
    server.check_document(uri);
    CHECK(checked_places(server, uri, version, text) == whole_check_places(uri, text));
}

// An edit of a declaration's own lines, which may change what the
// declarations that refer to it find, checks those again too: the edit of a
// member, of a function's closing brace or signature, of a type alias, or of
// the body of a function whose callers depend on its body. An edit whose
// dependents cover more than a quarter of the lines is checked whole.
TEST_CASE("language server checks again the declarations that refer to a changed declaration",
          "[language-server]") {
    const auto uri = std::string{"file:///dependents.cpp2"};
    auto text = std::string{
        "counter: type = {\n"
        "    public count: int = 0;\n"
        "    add: (inout this, n: int) = {\n"
        "        count += n;\n"
        "    }\n"
        "}\n"
        "number: type == int;\n"
        "twice: (x: int) -> int = x * 2;\n"
        "scale: (\n"
        "    x: int\n"
        ") -> int = {\n"
        "    return x * 3;\n"
        "}\n"
        "half: (x: int) -> _ = {\n"
        "    return x / 2;\n"
        "}\n"
        "pick: <T> (x: T) -> T = {\n"
        "    return x;\n"
        "}\n"
        "run: () -> int = {\n"
        "    c: counter = ();\n"
        "    c.add(1);\n"
        "    n: number = scale(2) + half(4) + pick(5);\n"
        "    return c.count + twice(n);\n"
        "}\n"
        "words: () -> int = {\n"
        "    c: counter = ();\n"
        "    c.add(\"x\");\n"
        "    return c.count;\n"
        "}\n"
        "main: () -> int = run();\n"};
    for (auto index = 0; index < 24; ++index) {
        text += "filler" + std::to_string(index) + ": (x: number) -> number = {\n    return x + 1;\n}\n";
    }
    cppfrontier::language_server server;
    server.translate_document({uri, 1, text});
    server.check_document(uri);
    auto version = std::uint64_t{1};
    struct edit final {
        const char* from;
        const char* to;
        bool partial = true;
    };
    for (const auto& [from, to, partial] : {
             edit{"count: int = 0;", "count: long = 0;"},
             edit{"count += n;\n    }\n", "count += n;\n    } // add\n"},
             edit{"(inout this, n: int)", "(inout this, n: int, m: int)"},
             edit{"(inout this, n: int, m: int)", "(inout this, n: int)"},
             edit{"twice: (x: int) -> int = x * 2;", "twice: (y: int) -> int = y * 2;"},
             edit{"twice: (y: int) -> int", "twice: (y: int) -> long"},
             edit{"number: type == int;", "number: type == double;", false},
             edit{"    x: int\n", "    x: double\n"},
             edit{"return x * 3;", "return x * 4;"},
             edit{"return x / 2;", "return x / 2.0;"},
             edit{"    return x;\n", "    return x.size();\n"},
             edit{"    return x.size();\n", "    return x;\n"},
             edit{"    } // add\n}\n", "    } // add\n    add: (inout this, s: std::string) = { }\n}\n"},
             edit{"    add: (inout this, s: std::string) = { }\n", ""},
             edit{"counter: type = {\n", "counter: type = {\n    public total: int = 0;\n"}}) {
        const auto at = text.find(from);
        REQUIRE(at != std::string::npos);
        text.replace(at, std::string_view{from}.size(), to);
        INFO(text);
        server.translate_document({uri, ++version, text});
        server.check_document(uri);
        CHECK(server.recheck_pending(uri) == partial);
        CHECK(checked_places(server, uri, version, text) == whole_check_places(uri, text));
    }
}

// An edit while the declarations' preamble is built is checked with the
// preamble there is, without waiting for the build.
TEST_CASE("language server answers an edit while the declarations' preamble is built",
          "[language-server][preamble]") {
    using cppfrontier::check_preamble;
    const auto uri = std::string{"file:///building.cpp2"};
    cppfrontier::language_server server;
    // After the server, so that a failure releases the build before the
    // server waits for it.
    auto release = std::promise<void>{};
    const auto held = release.get_future().share();
    server.translate_document({uri, 1, counter_program(0, false, "    c.add(1);\n")});
    server.check_document(uri);
    REQUIRE(server.prepare_pending(uri));
    server.prepare_document(uri, [held] { held.wait(); });
    CHECK(server.preparing(uri));
    CHECK_FALSE(server.prepare_pending(uri));
    auto text = counter_program(0, false, "    c.add(\"two\");\n");
    server.translate_document({uri, 2, text});
    server.check_document(uri);
    CHECK(server.preparing(uri));
    CHECK(server.last_preamble(uri) == check_preamble::directives);
    CHECK(checked_places(server, uri, 2, text) == whole_check_places(uri, text));
    CHECK(server.hover(uri, 2, {10, 5}).text == "c: counter");
    release.set_value();
    server.finish_preparing(uri);
    CHECK_FALSE(server.preparing(uri));
    text = counter_program(1, false, "    c.add(\"two\");\n");
    server.translate_document({uri, 3, text});
    server.check_document(uri);
    CHECK(server.last_preamble(uri) == check_preamble::moved_declarations);
    CHECK(checked_places(server, uri, 3, text) == whole_check_places(uri, text));
}

TEST_CASE("language server reports a conversion to std::unique_ptr of a base without a virtual destructor",
          "[language-server]") {
    cppfrontier::language_server server;
    server.open_document({"file:///delete.cpp2", 1,
                          "B: type = { }\nD: type = { this: B = (); }\n"
                          "main: () = {\n    p: std::unique_ptr<B> = new<D>();\n    _ = p;\n}\n"});
    server.check_document("file:///delete.cpp2");
    const auto issues = server.diagnostics("file:///delete.cpp2", 1);
    REQUIRE(issues.size() == 1);
    CHECK(issues[0].code == "delete-through-base");
    CHECK(issues[0].severity == cppfrontier::diagnostic_severity::error);
    CHECK(issues[0].span.begin.line == 4);
    CHECK(issues[0].span.begin.column == 29);
}

TEST_CASE("language server reports a last use moved past a holder whose Cpp1 class may point into it",
          "[language-server]") {
    cppfrontier::language_server server;
    server.open_document({"file:///holder.cpp2", 1,
                          "struct holder { const char* p; };\n"
                          "take: (copy s: std::string) = { _ = s; }\n"
                          "main: () = {\n    s: std::string = \"text\";\n    h: holder = (s.c_str());\n"
                          "    take(s);\n    _ = h;\n}\n"});
    server.check_document("file:///holder.cpp2");
    const auto issues = server.diagnostics("file:///holder.cpp2", 1);
    REQUIRE(issues.size() == 1);
    CHECK(issues[0].code == "unknown-holder-last-use");
    CHECK(issues[0].severity == cppfrontier::diagnostic_severity::error);
    CHECK(issues[0].span.begin.line == 6);
    CHECK(issues[0].message.starts_with("'s' is moved at its last use while 'h' is used later, on line 7,"));
}

namespace {

// Each edit of a rename as "line:column", or its error.
auto renamed(const cppfrontier::rename_response& value) -> std::vector<std::string> {
    if (!value.error.empty()) return {"error: " + value.error};
    auto result = std::vector<std::string>{};
    for (const auto& edit : value.edits) {
        result.push_back(std::to_string(edit.span.begin.line) + ":" + std::to_string(edit.span.begin.column));
    }
    return result;
}

}

TEST_CASE("language server renames each name that refers to a declaration", "[language-server][rename]") {
    const auto source = std::string{
        "widget: type = {\n"
        "    public count: int = 0;\n"
        "    bump: (inout this) = { this.count += 1; count += 1; }\n"
        "}\n"
        "twice: (w: widget) -> int = w.count * 2;\n"
        "show: <T> (x: T) -> T = x;\n"
        "main: () -> int = {\n"
        "    w: widget = ();\n"
        "    n := w.twice();\n"
        "    f := :() -> int = n$ + 1;\n"
        "    s: std::string = \"(n)$ items\";\n"
        "    return twice(w) + f() + show(n); // n twice\n"
        "}\n"};
    const auto uri = std::string{"file:///rename.cpp2"};
    cppfrontier::language_server server;
    server.open_document({uri, 1, source});
    REQUIRE(server.diagnostics(uri, 1).empty());
    const auto rename = [&](std::uint32_t line, std::uint32_t column, std::string_view name) {
        return renamed(server.rename(uri, 1, {line, column}, name));
    };
    using names = std::vector<std::string>;
    // A local, captured, interpolated and passed, not in a comment.
    CHECK(rename(9, 5, "total") == names{"9:5", "10:23", "11:24", "12:34"});
    // A member, through `this.` and implicitly, and after `.`.
    CHECK(rename(5, 31, "items") == names{"2:12", "3:33", "3:45", "5:31"});
    // A function, called by UFCS on an object of a Cpp2 type.
    CHECK(rename(9, 12, "double_it") == names{"5:1", "9:12", "12:12"});
    // A template parameter.
    CHECK(rename(6, 15, "U") == names{"6:8", "6:15", "6:21"});
    const auto prepared = server.prepare_rename(uri, 1, {9, 6});
    CHECK(prepared.error.empty());
    CHECK(prepared.name == "n");
    CHECK(prepared.span.begin.column == 5);
    CHECK(prepared.span.end.column == 6);
}

TEST_CASE("language server rejects a rename whose names it cannot all resolve or keep",
          "[language-server][rename]") {
    const auto source = std::string{
        "shape: type = { area: (virtual this) -> int = 0; }\n"
        "choice: @union type = { a: int; b: double; }\n"
        "color: @enum type = { red; green; }\n"
        "size2: (s: std::string) -> int = 2;\n"
        "f: (x: int) -> int = x;\n"
        "f: (x: std::string) -> int = 0;\n"
        "main: () -> int = {\n"
        "    s: std::string = ();\n"
        "    c := color::red;\n"
        "    k := 1;\n"
        "    return s.size2() + f(1) + f(s) + c.to_string().ssize() + k;\n"
        "}\n"};
    const auto uri = std::string{"file:///rejected.cpp2"};
    cppfrontier::language_server server;
    server.open_document({uri, 1, source});
    REQUIRE(server.diagnostics(uri, 1).empty());
    const auto error = [&](std::uint32_t line, std::uint32_t column, std::string_view name) {
        return server.rename(uri, 1, {line, column}, name).error;
    };
    using Catch::Matchers::ContainsSubstring;
    CHECK_THAT(error(1, 8, "x"), ContainsSubstring("'type' is a keyword"));
    CHECK_THAT(error(10, 5, "if"), ContainsSubstring("'if' is a keyword"));
    CHECK_THAT(error(10, 5, "1k"), ContainsSubstring("not an identifier"));
    CHECK_THAT(error(10, 5, "__k"), ContainsSubstring("reserved"));
    CHECK_THAT(error(10, 5, "s"), ContainsSubstring("'s' at rejected.cpp2:8:5 is already written"));
    CHECK_THAT(error(5, 1, "size2"), ContainsSubstring("is already written"));
    CHECK_THAT(error(8, 13, "text"), ContainsSubstring("is declared in"));
    CHECK_THAT(error(1, 17, "size"), ContainsSubstring("may override"));
    CHECK_THAT(error(2, 25, "first"), ContainsSubstring("@union"));
    CHECK_THAT(error(11, 40, "name"), ContainsSubstring("generated"));
    CHECK_THAT(error(4, 1, "length2"), ContainsSubstring("UFCS call"));
    CHECK(server.prepare_rename(uri, 1, {4, 1}).error.empty());
    CHECK_THAT(error(12, 1, "x"), ContainsSubstring("No name"));
    CHECK_THAT(error(11, 70, "x"), ContainsSubstring("No name"));
    // An enumerator, through its type.
    CHECK(renamed(server.rename(uri, 1, {9, 17}, "crimson")) == std::vector<std::string>{"3:23", "9:17"});
    // One overload, which the note names.
    const auto overload = server.rename(uri, 1, {11, 24}, "g");
    CHECK(renamed(overload) == std::vector<std::string>{"5:1", "11:24"});
    CHECK_THAT(overload.note, ContainsSubstring("1 other overload keeps the name"));
}

TEST_CASE("language server rejects a rename of a name a template's instantiations bind differently",
          "[language-server][rename]") {
    const auto source = std::string{
        "a: type = { go: (this) -> int = 1; }\n"
        "b: type = { go: (this) -> int = 2; }\n"
        "call_it: <T> (t: T) -> int = t.go();\n"
        "main: () -> int = call_it(a()) + call_it(b());\n"};
    const auto uri = std::string{"file:///dependent.cpp2"};
    cppfrontier::language_server server;
    server.open_document({uri, 1, source});
    REQUIRE(server.diagnostics(uri, 1).empty());
    CHECK_THAT(server.rename(uri, 1, {1, 13}, "run").error,
               Catch::Matchers::ContainsSubstring("'go' at dependent.cpp2:3:32"));
}

TEST_CASE("language server rejects a rename on a Cpp1 line and of a Cpp1 declaration",
          "[language-server][rename]") {
    const auto source = std::string{
        "int twice(int x) { return x * 2; }\n"
        "g: () -> int = twice(1);\n"
        "h: () -> int = 2;\n"
        "int use_h() { return h(); }\n"};
    const auto uri = std::string{"file:///mixed.cpp2"};
    cppfrontier::language_server server;
    server.open_document({uri, 1, source});
    REQUIRE(server.diagnostics(uri, 1).empty());
    using Catch::Matchers::ContainsSubstring;
    CHECK_THAT(server.rename(uri, 1, {2, 16}, "thrice").error, ContainsSubstring("declared on a Cpp1 line"));
    CHECK_THAT(server.rename(uri, 1, {1, 6}, "thrice").error, ContainsSubstring("Cpp1 line"));
    CHECK_THAT(server.rename(uri, 1, {3, 1}, "k").error, ContainsSubstring("'h' at mixed.cpp2:4:22 is on a Cpp1 line"));
}

TEST_CASE("language server renames a header's declaration in the files that include it",
          "[language-server][rename][headers]") {
    const auto root = test_support::scratch_dir("cppfrontier-rename-header");
    test_support::write_file(root / "h.h2", "// h\nN: namespace = { make: () -> int = 1; }\n");
    const auto main = "file://" + (root / "main.cpp2").string();
    const auto text = std::string{"#include \"h.h2\"\nmain: () -> int = N::make() + N::make();\n"};
    cppfrontier::language_server server;
    server.open_document({main, 1, text});
    REQUIRE(server.diagnostics(main, 1).empty());
    using Catch::Matchers::ContainsSubstring;
    // Without a workspace, what includes the header is not known.
    CHECK_THAT(server.rename(main, 1, {2, 23}, "build").error, ContainsSubstring("without a workspace folder"));
    server.set_workspace(root.string());
    auto result = server.rename(main, 1, {2, 23}, "build");
    REQUIRE(result.error.empty());
    auto places = std::vector<std::string>{};
    for (const auto& edit : result.edits) {
        places.push_back(std::filesystem::path{edit.uri}.filename().string() + ":" + std::to_string(edit.span.begin.line) +
                         ":" + std::to_string(edit.span.begin.column));
    }
    CHECK(places == std::vector<std::string>{"h.h2:2:18", "main.cpp2:2:22", "main.cpp2:2:34"});
    CHECK(result.edits.front().path == (root / "h.h2").string());
    // Another file that includes it, which is not open.
    test_support::write_file(root / "other.cpp2", "#include \"h.h2\"\ng: () -> int = N::make();\n");
    CHECK_THAT(server.rename(main, 1, {2, 23}, "build").error, ContainsSubstring("other.cpp2"));
    server.open_document({"file://" + (root / "other.cpp2").string(), 1, "#include \"h.h2\"\ng: () -> int = N::make();\n"});
    const auto both = server.rename(main, 1, {2, 23}, "build");
    CHECK(both.error.empty());
    CHECK(both.edits.size() == 4);
    // A document with errors.
    server.open_document({main, 2, "#include \"h.h2\"\nmain: () -> int = N::make(;\n"});
    CHECK_THAT(server.rename(main, 2, {2, 23}, "build").error, ContainsSubstring("has errors"));
}

namespace {

// The labels of the completion items at a position, in their order, each
// with its detail after `:` when it has one.
auto completed(const cppfrontier::language_server& server, const std::string& uri, std::uint64_t version,
               cppfrontier::source_position position) -> std::vector<std::string> {
    auto items = server.completion(uri, version, position);
    std::ranges::stable_sort(items, {}, &cppfrontier::completion_item::sort);
    auto result = std::vector<std::string>{};
    for (const auto& item : items) result.push_back(item.detail.empty() ? item.label : item.label + ": " + item.detail);
    return result;
}

auto has(const std::vector<std::string>& values, std::string_view value) -> bool {
    return std::ranges::find(values, value) != values.end();
}

}

TEST_CASE("language server completes members, UFCS functions, qualified names and names in scope",
          "[language-server][completion]") {
    const auto source = std::string{
        "N: namespace = {\n"
        "widget: type = {\n"
        "    public count: int = 0;\n"
        "    secret: int = 1;\n"
        "    operator=: (out this, c: int) = { count = c; }\n"
        "    bump: (inout this) = { count += secret; }\n"
        "}\n"
        "twice: (w: widget) -> int = w.count * 2;\n"
        "}\n"
        "color: @enum type = { red; green; }\n"
        "describe: (s: std::string) -> int = s.ssize();\n"
        "main: () -> int = {\n"
        "    w: N::widget = (1);\n"
        "    s: std::string = \"x\"; // w.\n"
        "    n := w.count;\n"
        "    return n;\n"
        "}\n"};
    const auto uri = std::string{"file:///complete.cpp2"};
    cppfrontier::language_server server;
    server.open_document({uri, 1, source});
    REQUIRE(server.diagnostics(uri, 1).empty());
    using names = std::vector<std::string>;
    // Members, then a function UFCS calls on the object, found in its type's namespace.
    CHECK(completed(server, uri, 1, {15, 12}) == names{"bump: ()", "count: int", "twice: (in widget) -> int"});
    // Inside the type its private members too; a prefix filters.
    CHECK(completed(server, uri, 1, {6, 40}) == names{"secret: int"});
    // Names in scope, innermost first, then keywords.
    auto plain = completed(server, uri, 1, {16, 12});
    REQUIRE(plain.size() > 5);
    CHECK(names{plain.begin(), plain.begin() + 5} == names{"n: int", "s: std::string", "w: N::widget",
                                                         "main: () -> int", "describe: (in std::string) -> int"});
    CHECK(has(plain, "inspect"));
    CHECK(has(plain, "N"));
    // Not in a comment or a string, nor after a declaration's `:`.
    CHECK(completed(server, uri, 1, {14, 32}).empty());
    CHECK(completed(server, uri, 1, {14, 24}).empty());
    CHECK(completed(server, uri, 1, {13, 7}).empty());

    // Text that does not parse completes from the last check.
    auto text = source;
    text.replace(text.find("    return n;"), 13,
                 "    w.\n    s.si\n    N::\n    color::\n    @\n    this.\n    return n;");
    server.translate_document({uri, 2, text});
    CHECK(server.diagnostics(uri, 2).size() > 0);
    CHECK(completed(server, uri, 2, {16, 7}) == names{"bump: ()", "count: int", "twice: (in widget) -> int"});
    const auto string_members = completed(server, uri, 2, {17, 9});
    CHECK(has(string_members, "size: () -> std::size_t"));
    CHECK(std::ranges::none_of(string_members, [](const std::string& value) { return !value.starts_with("si"); }));
    CHECK(completed(server, uri, 2, {17, 7}).back() == "describe: (in std::string) -> int");
    CHECK(completed(server, uri, 2, {18, 8}) == names{"twice: (in widget) -> int", "widget"});
    const auto enumerators = completed(server, uri, 2, {19, 12});
    CHECK(has(enumerators, "red: const color"));
    CHECK(has(enumerators, "green: const color"));
    const auto metafunctions = completed(server, uri, 2, {20, 6});
    CHECK(has(metafunctions, "enum: metafunction"));
    CHECK(has(metafunctions, "value: metafunction"));
    CHECK(completed(server, uri, 2, {21, 10}).empty());
}

TEST_CASE("language server completes the members of `this` in a member function", "[language-server][completion]") {
    const auto uri = std::string{"file:///complete_this.cpp2"};
    cppfrontier::language_server server;
    server.open_document({uri, 1, "t: type = {\n    v: int = 0;\n    f: (this) -> int = {\n        return v;\n    }\n}\n"
                                  "main: () -> int = t().f();\n"});
    REQUIRE(server.diagnostics(uri, 1).empty());
    server.translate_document({uri, 2, "t: type = {\n    v: int = 0;\n    f: (this) -> int = {\n        this.\n"
                                       "        return v;\n    }\n}\nmain: () -> int = t().f();\n"});
    CHECK(completed(server, uri, 2, {4, 14}) == std::vector<std::string>{"f: () -> int", "v: int"});
}

namespace {

// The signatures of the call open at the last `@` in `text`, which is not in the text
// itself: each label with the parameters that arguments give in brackets,
// then the active signature and the argument.
auto called(cppfrontier::language_server& server, const std::string& uri, std::uint64_t version, std::string text)
    -> std::vector<std::string> {
    const auto at = text.rfind('@');
    text.erase(at, 1);
    const auto line = static_cast<std::uint32_t>(std::count(text.begin(), text.begin() + static_cast<std::ptrdiff_t>(at), '\n') + 1);
    const auto start = at == 0 ? std::string::npos : text.rfind('\n', at - 1);
    const auto column = static_cast<std::uint32_t>(start == std::string::npos ? at + 1 : at - start);
    server.translate_document({uri, version, text});
    const auto help = server.signature_help(uri, version, {line, column});
    auto result = std::vector<std::string>{};
    for (const auto& value : help.signatures) {
        auto label = value.label;
        for (const auto& [begin, end] : std::views::reverse(value.parameters)) {
            label.insert(end, "]").insert(begin, "[");
        }
        result.push_back(std::move(label));
    }
    if (!result.empty()) result.push_back(std::to_string(help.active) + "/" + std::to_string(help.argument));
    return result;
}

}

TEST_CASE("language server gives the signatures of the call open at a position", "[language-server][signature]") {
    const auto before = std::string{
        "N: namespace = {\n"
        "widget: type = {\n"
        "    public count: int = 0;\n"
        "    operator=: (out this, c: int) = { count = c; }\n"
        "    operator=: (out this, a: int, b: int) = { count = a + b; }\n"
        "    bump: (inout this) = { count += 1; }\n"
        "    bump: (inout this, by: int, copy times: int) -> int = { count += by * times; return count; }\n"
        "}\n"
        "scale: (w: widget, factor: int) -> int = w.count * factor;\n"
        "}\n"
        "pair_of: @value type = { public a: int = 0; operator=: (out this) = {} }\n"
        "add: (x: int, y: int) -> int = x + y;\n"
        "show: <T> (x: T, rest...: _) = { _ = x; _ = sizeof...(rest); }\n"
        "main: () -> int = {\n"
        "    w: N::widget = (1);\n"
        "    v: std::vector<int> = (1, 2);\n"
        "    w.bump();\n"
        "    _ = w;\n"
        "    n := std::max(1, 2);\n"};
    const auto after = std::string{"    return n + v.ssize();\n}\n"};
    const auto uri = std::string{"file:///signature.cpp2"};
    cppfrontier::language_server server;
    server.open_document({uri, 1, before + after});
    CHECK(server.diagnostics(uri, 1).empty());
    auto version = std::uint64_t{1};
    const auto at = [&](const std::string& line) { return called(server, uri, ++version, before + line + "\n" + after); };
    using names = std::vector<std::string>;
    const auto add = std::string{"add: ([in x: int], [in y: int]) -> int"};
    CHECK(at("    add(@") == names{add, "0/0"});
    CHECK(at("    add(1, @);") == names{add, "0/1"});
    CHECK(at("    add(1, @2);") == names{add, "0/1"});
    // The innermost call, past groups, lists, template arguments and strings.
    CHECK(at("    add(1, add(2, @") == names{add, "0/1"});
    CHECK(at("    add(add(1, 2), @") == names{add, "0/1"});
    CHECK(at("    add((1 + @") == names{add, "0/0"});
    CHECK(at("    add(v[@") == names{add, "0/0"});
    CHECK(at("    add(std::pair<int, int>(1, 2).first, @") == names{add, "0/1"});
    CHECK(at("    add(1 < 2, @") == names{add, "0/1"});
    CHECK(at("    add(\"a, (b\", @") == names{add, "0/1"});
    CHECK(at("    add(1, 2)@;").empty());
    CHECK(at("    add(1, 2); @").empty());
    CHECK(at("    if (@").empty());
    CHECK(at("    // add(@").empty());
    CHECK(at("    f: (x: int, @").empty());
    CHECK(at("    add(:() = { @").empty());
    // Overloads: the first that takes the arguments written is active.
    CHECK(at("    w.bump(@") == names{"bump: ()", "bump: ([in by: int], [copy times: int]) -> int", "1/0"});
    CHECK(at("    w.bump(1, @") == names{"bump: ()", "bump: ([in by: int], [copy times: int]) -> int", "1/1"});
    // The object of a UFCS call is not one of its arguments.
    CHECK(at("    w.scale(@") == names{"scale: (in w: widget, [in factor: int]) -> int", "0/0"});
    CHECK(at("    N::scale(w, @") == names{"scale: ([in w: widget], [in factor: int]) -> int", "0/1"});
    CHECK(at("    show(1, 2, 3, @") == names{"show: ([in x: T], [in rest...: _])", "0/3"});
    CHECK(at("    show<int>(@") == names{"show: ([in x: T], [in rest...: _])", "0/0"});
    // Constructors, of a call and of a declaration's list.
    const auto widget = names{"widget: ([in c: int])", "widget: ([in a: int], [in b: int])", "1/1"};
    CHECK(at("    N::widget(1, @") == widget);
    CHECK(at("    u: N::widget = (1, @") == widget);
    CHECK(at("    u: const N::widget = (1, @") == widget);
    CHECK(at("    n = (1 + @").empty());
    const auto vectors = at("    u: std::vector<int> = (@");
    CHECK(std::ranges::any_of(vectors, [](const std::string& value) { return value.starts_with("vector: ([copy n: "); }));
    // Members of a class that Cpp2 code does not declare, by its library's
    // names without their underscores.
    const auto pushes = at("    v.push_back(@");
    REQUIRE(pushes.size() == 3);
    CHECK(pushes.front().starts_with("push_back: ([in x: "));
    // Another function that Cpp2 code does not declare, where the last check has the call.
    CHECK(at("    std::max(@").empty());
    auto text = before + after;
    text.replace(text.find("std::max(1, 2)"), 14, "std::max(1, @");
    const auto max = called(server, uri, ++version, text);
    REQUIRE(max.size() == 2);
    CHECK(max.front().starts_with("std::max: ([in "));
    CHECK(max.back() == "0/1");
}

TEST_CASE("language server gives the signatures of a header's functions", "[language-server][signature][headers]") {
    const auto root = test_support::scratch_dir("cppfrontier-signature-header");
    test_support::write_file(root / "h.h2", "N: namespace = { make: (count: int) -> int = count; }\n");
    const auto uri = "file://" + (root / "main.cpp2").string();
    cppfrontier::language_server server;
    server.open_document({uri, 1, "#include \"h.h2\"\nmain: () -> int = {\n    return 0;\n}\n"});
    REQUIRE(server.diagnostics(uri, 1).empty());
    CHECK(called(server, uri, 2, "#include \"h.h2\"\nmain: () -> int = {\n    N::make(@\n    return 0;\n}\n") ==
          std::vector<std::string>{"make: ([in count: int]) -> int", "0/0"});
}

TEST_CASE("language server reports what may throw in a function declared noexcept", "[language-server][checked-noexcept]") {
    auto options = cppfrontier::translation_options{};
    REQUIRE(options.experiments.enable("checked-noexcept"));
    cppfrontier::language_server server{options};
    server.open_document({"file:///noexcept.cpp2", 1, "f: () noexcept = { throw(1); }\nmain: () = f();\n"});
    server.check_document("file:///noexcept.cpp2");
    const auto issues = server.diagnostics("file:///noexcept.cpp2", 1);
    REQUIRE(issues.size() == 1);
    CHECK(issues[0].code == "noexcept-throws");
    CHECK(issues[0].span.begin.line == 1);
    CHECK(issues[0].span.begin.column == 20);
}
