#include <catch2/catch_all.hpp>
#include <cppfrontier/experiments.hpp>
#include <cppfrontier/translator.hpp>

#include <algorithm>
#include <filesystem>
#include <memory>
#include <optional>
#include <string>

#include <sys/resource.h>

#include "../../src/declaration_bindings.hpp"
#include "test_support.hpp"

namespace {

// The processor time translating `source(4 * size)` takes over the time
// `source(size)` takes: about 4 for a linear pass, 16 for a quadratic one.
// With `too_deep`, both sources are nested too deep. Translated with `options`.
template<class Source>
auto growth(Source source, int size, bool too_deep = false,
            const cppfrontier::translation_options& options = {}) -> double {
    const auto run = [&](int count) {
        return [&, text = source(count)] {
            const auto result = cppfrontier::translator{}.translate_source(text, options);
            if (too_deep) {
                REQUIRE(result.diagnostics.size() == 1);
                CHECK(result.diagnostics.front().code == "nesting-too-deep");
            }
            else {
                CHECK_FALSE(result.has_errors());
            }
        };
    };
    const auto [small, large] = test_support::least_seconds(run(size), run(4 * size));
    UNSCOPED_INFO(small << " s for size " << size << ", " << large << " s for " << 4 * size);
    return large / small;
}

auto repeat(std::string_view text, int count) -> std::string {
    auto result = std::string{};
    for (auto index = 0; index < count; ++index) result += text;
    return result;
}

}

TEST_CASE("a chain of postfix operators is rejected in linear time", "[scaling][hunt]") {
    CHECK(growth([](int count) {
        return "f: (p: _) -> int = p" + repeat("*", count) + ";\nmain: () = { }\n";
    }, 1100, true) < 8);
}

TEST_CASE("a chain of const qualifiers is rejected in linear time", "[scaling][hunt]") {
    CHECK(growth([](int count) {
        return "f: (p: " + repeat("const ", count) + "int) = { }\nmain: () = { }\n";
    }, 1100, true) < 8);
}

TEST_CASE("a chain of UFCS calls is rejected in linear time", "[scaling][hunt]") {
    CHECK(growth([](int count) {
        return "g: (x: int) -> int = x + 1;\nmain: () = { x := 1; std::cout << x" +
            repeat(".g()", count) + "; }\n";
    }, 600, true) < 8);
}

TEST_CASE("parentheses and member chains nested too deep are rejected in linear time",
          "[scaling][hunt]") {
    CHECK(growth([](int count) {
        return "main: () = { x := " + std::string(count, '(') + "1; }\n";
    }, 3000, true) < 8);
    CHECK(growth([](int count) {
        return "main: () = { x := " + std::string(count, '(') + "1" + std::string(count, ')') +
            "; }\n";
    }, 3000, true) < 8);
    CHECK(growth([](int count) {
        return "main: () = { a := 1; x := " + repeat("a.", count) + "b; }\n";
    }, 3000, true) < 8);
}

TEST_CASE("an else-if chain is rejected in linear time", "[scaling][hunt]") {
    CHECK(growth([](int count) {
        auto text = std::string{"f: (x: int) -> int = {\n"};
        for (auto index = 0; index < count; ++index) {
            text += (index == 0 ? "    if x == " : "    else if x == ") + std::to_string(index) +
                " { return " + std::to_string(index) + "; }\n";
        }
        return text + "    return -1;\n}\nmain: () = { }\n";
    }, 1100, true) < 8);
}

TEST_CASE("a chain of bases is translated in linear time", "[scaling][hunt]") {
    CHECK(growth([](int count) {
        auto text = std::string{"B0: type = { }\n"};
        for (auto index = 1; index < count; ++index) {
            text += "B" + std::to_string(index) + ": type = { this: B" +
                std::to_string(index - 1) + " = (); }\n";
        }
        return text + "main: () = { }\n";
    }, 250) < 8);
}

TEST_CASE("a type of many bases is translated in linear time", "[scaling][hunt]") {
    CHECK(growth([](int count) {
        auto text = std::string{};
        auto derived = std::string{"D: type = {\n"};
        for (auto index = 0; index < count; ++index) {
            text += "B" + std::to_string(index) + ": type = { }\n";
            derived += "    this: B" + std::to_string(index) + " = ();\n";
        }
        return text + derived + "}\nmain: () = { }\n";
    }, 150) < 8);
}

TEST_CASE("an inspect of many alternatives is translated in linear time", "[scaling][hunt]") {
    CHECK(growth([](int count) {
        auto text = std::string{"f: (x: int) -> int = inspect x -> int {\n"};
        for (auto index = 0; index < count; ++index) {
            text += "    is " + std::to_string(index) + " = " + std::to_string(index) + ";\n";
        }
        return text + "    is _ = -1;\n};\nmain: () = { }\n";
    }, 250) < 8);
}

TEST_CASE("inspects nested in alternatives' values are translated in quadratic time at most",
          "[scaling][hunt]") {
    CHECK(growth([](int count) {
        auto value = std::string{"0"};
        for (auto index = 0; index < count; ++index) {
            value = "inspect x -> int { is " + std::to_string(index) + " = " + value +
                "; is _ = x; }";
        }
        return "f: (x: int) -> int = " + value + ";\nmain: () = { }\n";
    }, 25) < 24);
}

TEST_CASE("many function expressions are translated in linear time", "[scaling][hunt]") {
    CHECK(growth([](int count) {
        auto text = std::string{};
        for (auto index = 0; index < count; ++index) {
            const auto number = std::to_string(index);
            text += "f" + number + ": () -> int = { g := :() -> int = " + number +
                "; return g(); }\n";
        }
        return text + "main: () = { }\n";
    }, 150) < 8);
}

TEST_CASE("a chain of deduced functions each calling the next is ordered in linear time",
          "[scaling][hunt]") {
    CHECK(growth([](int count) {
        auto text = std::string{};
        for (auto index = 0; index < count; ++index) {
            text += "f" + std::to_string(index) + ": () -> _ = f" + std::to_string(index + 1) +
                "() + 1;\n";
        }
        return text + "f" + std::to_string(count) + ": () -> _ = 0;\nmain: () = { }\n";
    }, 250) < 8);
}

// Each declaration of these chains is defined ahead of the one before it.
TEST_CASE("chains of types each holding the next are ordered in linear time",
          "[scaling][hunt]") {
    CHECK(growth([](int count) {
        auto text = std::string{};
        for (auto index = 0; index < count; ++index) {
            text += "T" + std::to_string(index) + ": type = { public t: T" +
                std::to_string(index + 1) + " = (); }\n";
        }
        return text + "T" + std::to_string(count) + ": type = { }\nmain: () = { }\n";
    }, 150) < 8);
}

TEST_CASE("a chain of @value types each holding the previous is translated in linear time",
          "[scaling][hunt]") {
    CHECK(growth([](int count) {
        auto text = std::string{"V0: @value type = { public d: double = 0; }\n"};
        for (auto index = 1; index < count; ++index) {
            text += "V" + std::to_string(index) + ": @value type = { public v: V" +
                std::to_string(index - 1) + " = (); }\n";
        }
        return text + "main: () = { }\n";
    }, 150) < 8);
}

TEST_CASE("a name of many qualifiers is resolved in quadratic time at most", "[scaling][hunt]") {
    // Each qualifier is looked up as its own name, a copy of the name's leading
    // parts, so the time may grow quadratically, up to the about 1000
    // qualifiers that the nesting limit allows.
    CHECK(growth([](int count) {
        return "f: (x: A" + repeat("::A", count) + ") = { _ = A" + repeat("::A", count) +
            "; }\nmain: () = { }\n";
    }, 250) < 24);
}

TEST_CASE("a name of more qualifiers than the nesting limit allows is rejected in linear time",
          "[scaling][hunt]") {
    // Each `::` nests what it qualifies a link, as a `.` does.
    CHECK(growth([](int count) {
        return "f: (x: A" + repeat("::A", count) + ") = { _ = A" + repeat("::A", count) +
            "; }\nmain: () = { }\n";
    }, 5000, true) < 8);
}

TEST_CASE("a type of many initialized members is translated in linear time",
          "[scaling][hunt]") {
    CHECK(growth([](int count) {
        auto members = std::string{};
        auto functions = std::string{};
        for (auto index = 0; index < count; ++index) {
            const auto number = std::to_string(index);
            members += "    m" + number + ": int = " + number + ";\n";
            functions += "    f" + number + ": (this) -> int = m" + number + ";\n";
        }
        return "S: type = {\n" + members + functions + "}\nmain: () = { }\n";
    }, 250) < 8);
}

TEST_CASE("a template of many parameters is translated in linear time", "[scaling][hunt]") {
    CHECK(growth([](int count) {
        auto text = std::string{"f: <T0"};
        for (auto index = 1; index < count; ++index) text += ", T" + std::to_string(index);
        return text + "> () = { }\nmain: () = { }\n";
    }, 1000) < 8);
}

TEST_CASE("many types with metafunctions are translated in linear time", "[scaling][hunt]") {
    CHECK(growth([](int count) {
        auto text = std::string{};
        for (auto index = 0; index < count; ++index) {
            text += "E" + std::to_string(index) + ": @enum type = { a; b; c; }\n";
        }
        return text + "main: () = { }\n";
    }, 40) < 8);
}

TEST_CASE("an @enum of many enumerators is translated in linear time", "[scaling][hunt]") {
    CHECK(growth([](int count) {
        auto text = std::string{"E: @enum type = {\n"};
        for (auto index = 0; index < count; ++index) text += "    e" + std::to_string(index) + ";\n";
        return text + "}\nmain: () = { }\n";
    }, 200) < 8);
}

TEST_CASE("many capturing function expressions in one function are translated in linear time",
          "[scaling][hunt]") {
    CHECK(growth([](int count) {
        auto text = std::string{"main: () = {\n    x := 1;\n"};
        for (auto index = 0; index < count; ++index) {
            text += "    f" + std::to_string(index) + " := :() -> int = x$ + " +
                std::to_string(index) + ";\n";
        }
        return text + "}\n";
    }, 250) < 8);
}

TEST_CASE("many defers in one function are translated in linear time", "[scaling][hunt]") {
    auto options = cppfrontier::translation_options{};
    REQUIRE(options.experiments.enable("defer"));
    // Long names, which each copy of the names read after a return allocates.
    CHECK(growth([](int count) {
        const auto name = std::string{"accumulated_total_of_every_deferred_value"};
        auto text = "f: () -> int = {\n    " + name + " := 1;\n";
        for (auto index = 0; index < count; ++index) {
            text += "    defer { " + name + " += " + name;
            for (auto mention = 0; mention < 6; ++mention) text += " + " + name;
            text += "; }\n";
        }
        return text + "    return " + name + ";\n}\n";
    }, 300, false, options) < 8);
}

TEST_CASE("a long else-if chain is translated in linear time", "[scaling][hunt]") {
    CHECK(growth([](int count) {
        auto text = std::string{"f: (s: std::string) -> int = {\n    x := s;\n"};
        for (auto index = 0; index < count; ++index) {
            text += std::string{index == 0 ? "    if" : "    else if"} + " x == \"" +
                std::to_string(index) + "\" { return " + std::to_string(index) + "; }\n";
        }
        return text + "    return -1;\n}\n";
    }, 250) < 8);
}

TEST_CASE("deeply nested parentheses are translated in quadratic time at most",
          "[scaling][hunt]") {
    CHECK(growth([](int count) {
        return "main: () = { x := 1; y := " + std::string(count, '(') + "x" +
            std::string(count, ')') + "; }\n";
    }, 60) < 24);
}

TEST_CASE("chains of constants each waiting for a later function are ordered in linear time",
          "[scaling][hunt]") {
    CHECK(growth([](int count) {
        auto text = std::string{};
        for (auto index = 0; index < count; ++index) {
            text += "k" + std::to_string(index) + ": int == u::f() + k" +
                std::to_string(index + 1) + ";\n";
        }
        return text + "k" + std::to_string(count) +
            ": int == 0;\nu: namespace = { f: () -> int == 1; }\nmain: () = { }\n";
    }, 250) < 8);
}

TEST_CASE("chains of concepts each naming a later one are ordered in linear time",
          "[scaling][hunt]") {
    CHECK(growth([](int count) {
        auto text = std::string{};
        for (auto index = 0; index < count; ++index) {
            text += "C" + std::to_string(index) + ": <T> concept = C" +
                std::to_string(index + 1) + "<T> || std::is_integral_v<T>;\n";
        }
        return text + "C" + std::to_string(count) +
            ": <T> concept = sizeof(T) > limit;\nsize_of_int: () -> std::size_t == sizeof(int);\n"
            "limit: std::size_t == size_of_int();\nmain: () = { }\n";
    }, 100) < 8);
}

TEST_CASE("type aliases each naming a later one, named by template heads, are defined early in "
          "linear time", "[scaling][hunt]") {
    CHECK(growth([](int count) {
        auto text = std::string{};
        for (auto index = 0; index < count; ++index) {
            const auto number = std::to_string(index);
            text += "A" + number + ": type == A" + std::to_string(index + 1) + ";\n";
            text += "B" + number + ": <T: type = A" + number + "> type = { }\n";
            text += "k" + number + ": int == " + number + ";\n";
            text += "C" + number + ": <T> concept = sizeof(T) > k" + number + ";\n";
        }
        return text + "A" + std::to_string(count) + ": type == int;\nmain: () = { }\n";
    }, 100) < 8);
}

TEST_CASE("type-scope constants each naming the two before are ordered in linear time",
          "[scaling][hunt]") {
    CHECK(growth([](int count) {
        auto text = std::string{"t: type = {\n    k0: int == 1;\n    k1: int == 1;\n"};
        for (auto index = 2; index < count; ++index) {
            text += "    k" + std::to_string(index) + ": int == k" + std::to_string(index - 1) +
                " + t::k" + std::to_string(index - 2) + ";\n";
        }
        return text + "}\nmain: () = { }\n";
    }, 50) < 8);
}

TEST_CASE("deduced member functions that may call each other are ordered in quadratic time at most",
          "[scaling][hunt]") {
    CHECK(growth([](int count) {
        auto text = std::string{};
        for (auto index = 0; index < count; ++index) {
            text += "T" + std::to_string(index) + ": type = { f: (this) -> _ = T" +
                std::to_string(index + 1) + "().f() + 1; }\n";
        }
        return text + "T" + std::to_string(count) + ": type = { f: (this) -> _ = 0; }\n" +
            "main: () = { }\n";
    }, 40) < 24);
}

TEST_CASE("a run of adjacent string literals is translated in linear time", "[scaling][hunt]") {
    CHECK(growth([](int count) {
        auto text = std::string{"main: () = { s: std::string = "};
        for (auto index = 0; index < count; ++index) text += "\"a" + std::to_string(index) + "\" ";
        return text + "; std::cout << s; }\n";
    }, 1000) < 8);
}

TEST_CASE("many interpolated literals on one line are translated in linear time",
          "[scaling][hunt]") {
    CHECK(growth([](int count) {
        auto text = std::string{"main: () = { x := 1;"};
        for (auto index = 0; index < count; ++index) {
            text += std::string(40, ' ') + "std::cout << \"(x)$\";";
        }
        return text + " }\n";
    }, 250) < 8);
}

TEST_CASE("a literal of many interpolations is translated in linear time", "[scaling][hunt]") {
    CHECK(growth([](int count) {
        return "main: () = { x := 1; std::cout << \"" + repeat("(x)$ ", count) + "\"; }\n";
    }, 250) < 8);
}

TEST_CASE("many function expressions on one line are translated in linear time",
          "[scaling][hunt]") {
    CHECK(growth([](int count) {
        auto text = std::string{"main: () = { x := 1; y := 0"};
        for (auto index = 0; index < count; ++index) {
            text += " +" + std::string(120, ' ') + ":() -> int = x$;()";
        }
        return text + "; std::cout << y; }\n";
    }, 100) < 8);
}

TEST_CASE("a copy constructor of many member assignments is translated in linear time",
          "[scaling][hunt]") {
    CHECK(growth([](int count) {
        auto members = std::string{};
        auto statements = std::string{};
        for (auto index = 0; index < count; ++index) {
            const auto number = std::to_string(index);
            members += "    m" + number + ": int = " + number + ";\n";
            // Every fourth member is copied from `that` by a generated initializer.
            if (index % 4 != 0) statements += "        m" + number + " = that.m" + number + ";\n";
        }
        return "S: type = {\n" + members + "    operator=: (out this) = { }\n" +
            "    operator=: (out this, that) = {\n" + statements + "    }\n}\nmain: () = { }\n";
    }, 1000) < 8);
}

TEST_CASE("a function expression of many captures is translated in linear time",
          "[scaling][hunt]") {
    CHECK(growth([](int count) {
        auto locals = std::string{};
        auto sum = std::string{"0"};
        for (auto index = 0; index < count; ++index) {
            const auto number = std::to_string(index);
            locals += "x" + number + " := " + number + "; ";
            sum += " + x" + number + "$";
        }
        return "main: () = { " + locals + "f := :() -> int = " + sum +
            "; std::cout << f(); }\n";
    }, 1000) < 8);
}

TEST_CASE("a function of many locals and branches is analyzed in linear time",
          "[scaling][hunt]") {
    // Each path's state of the locals shares what the path leaves unchanged.
    CHECK(growth([](int count) {
        auto locals = std::string{};
        auto branches = std::string{};
        for (auto index = 0; index < count; ++index) {
            const auto name = "x" + std::to_string(index);
            locals += name + " := " + std::to_string(index) + "; ";
            branches += "if " + name + " > 5 { " + name + " = 1; } else { return; } ";
            branches += "while " + name + " < 3 { " + name + "++; } ";
            branches += "try { " + name + " = 2; } catch (_) { } ";
        }
        return "f: () = { " + locals + branches + "}\nmain: () = { }\n";
    }, 250) < 8);
}

TEST_CASE("many deferred locals initialized in order are analyzed in linear time",
          "[scaling][hunt]") {
    CHECK(growth([](int count) {
        auto locals = std::string{};
        auto assignments = std::string{};
        auto uses = std::string{};
        for (auto index = 0; index < count; ++index) {
            const auto name = "x" + std::to_string(index);
            locals += name + ": int; ";
            assignments += name + " = " + std::to_string(index) + "; ";
            uses += "std::cout << " + name + "; ";
        }
        return "main: () = { " + locals + assignments + uses + "}\n";
    }, 1000) < 8);
}

TEST_CASE("a try block and a loop of many statements that may leave are analyzed in linear time",
          "[scaling][hunt]") {
    // Joining the paths out of each visits the locals as the paths change them.
    CHECK(growth([](int count) {
        auto locals = std::string{};
        auto tried = std::string{};
        auto looped = std::string{};
        for (auto index = 0; index < count; ++index) {
            const auto name = "x" + std::to_string(index);
            locals += name + " := " + std::to_string(index) + "; ";
            tried += name + " = 1; ";
            looped += name + " = 2; if " + name + " > 0 { break; } ";
        }
        return "f: () = { " + locals + "try { " + tried + "} catch (_) { } while true { " +
            looped + "} }\nmain: () = { }\n";
    }, 1000) < 8);
}

TEST_CASE("a chain of views each copying the one before is analyzed in linear time",
          "[scaling][hunt]") {
    // What each view refers to is found once, from what the one before refers to.
    CHECK(growth([](int count) {
        auto text = std::string{"main: () = {\n    s: std::string = \"a\";\n"
                                "    v0: std::string_view = s;\n"};
        for (auto index = 1; index < count; ++index) {
            text += "    v" + std::to_string(index) + ": std::string_view = v" +
                std::to_string(index - 1) + ";\n";
        }
        return text + "    std::cout << v" + std::to_string(count - 1) + " << s;\n}\n";
    }, 1000) < 8);
}

namespace {

// `count` locals each deduced from the one before, the first a view.
auto deduced_chain(int count) -> std::string {
    auto text = std::string{"main: () = {\n    s: std::string = \"a\";\n"
                            "    v0: std::string_view = s;\n"};
    for (auto index = 1; index < count; ++index) {
        text += "    v" + std::to_string(index) + " := v" + std::to_string(index - 1) + ";\n";
    }
    return text + "    std::cout << v" + std::to_string(count - 1) + " << s;\n}\n";
}

// `count` function expressions each calling the one before, the first
// reading a local through its address.
auto closure_chain(int count) -> std::string {
    auto text = std::string{"main: () = {\n    s: std::string = \"a\";\n"
                            "    f0 := :() = std::cout << s&$*;\n"};
    for (auto index = 1; index < count; ++index) {
        text += "    f" + std::to_string(index) + " := :() = f" + std::to_string(index - 1) +
            "$();\n";
    }
    return text + "    f" + std::to_string(count - 1) + "();\n    std::cout << s;\n}\n";
}

}

TEST_CASE("a chain of locals each deduced from the one before is analyzed in linear time",
          "[scaling][hunt]") {
    // Each local copies the one before, whose type it has, so what it refers
    // to is found once, from what the one before refers to.
    CHECK(growth(deduced_chain, 250) < 8);
}

TEST_CASE("function expressions each calling the one before are analyzed in linear time",
          "[scaling][hunt]") {
    // Each function expression copies the one before into its capture, so
    // what it refers to is found once, from what the one before refers to.
    CHECK(growth(closure_chain, 125) < 8);
}

TEST_CASE("chains of deduced locals and of function expressions are analyzed in linear memory",
          "[scaling][hunt]") {
    // The uses through what each refers to are not listed again for each
    // later one: chains of 2000 grow the peak resident memory by tens of
    // megabytes, where a list for each would take gigabytes.
    const auto peak_kilobytes = [] {
        auto usage = rusage{};
        getrusage(RUSAGE_SELF, &usage);
        return usage.ru_maxrss;
    };
    const auto before = peak_kilobytes();
    for (const auto& text : {deduced_chain(2000), closure_chain(2000)}) {
        CHECK_FALSE(cppfrontier::translator{}.translate_source(text).has_errors());
    }
    const auto grown = peak_kilobytes() - before;
    UNSCOPED_INFO("peak resident memory grew by " << grown << " KB");
    CHECK(grown < 300 * 1024);
}

TEST_CASE("many joining threads each capturing a local are analyzed in linear time",
          "[scaling][hunt]") {
    // What the threads of a block refer to is found once for the block.
    CHECK(growth([](int count) {
        auto locals = std::string{};
        auto threads = std::string{};
        auto takes = std::string{};
        for (auto index = 0; index < count; ++index) {
            const auto name = "s" + std::to_string(index);
            locals += name + ": std::string = \"a\"; ";
            threads += "t" + std::to_string(index) + ": std::jthread = (:() = std::cout << " +
                name + "&$*;); ";
            takes += "take(" + name + "); ";
        }
        return "take: (copy s: std::string) = std::cout << s;\nmain: () = { " + locals +
            threads + takes + "}\n";
    }, 125) < 8);
}

TEST_CASE("the declaration bindings are built in linear time", "[scaling][bindings]") {
    const auto run = [](int count) {
        auto text = std::string{"#include <vector>\nN: namespace = {\n"};
        for (auto index = 0; index < count; ++index) {
            const auto name = std::to_string(index);
            text += "    t" + name + ": type = { public v: std::vector<int> = (); f: (this) -> int = v.size(); }\n";
            text += "    f" + name + ": (x: t" + name + ") -> int = x.f() + f" +
                std::to_string(index == 0 ? 0 : index - 1) + "(t" + name + "());\n";
        }
        text += "}\nmain: () = { }\n";
        // Shared, so that the scopes' references into the program stay valid.
        const auto result = std::make_shared<const cppfrontier::translation_result>(
            cppfrontier::translator{}.translate_source(text));
        CHECK_FALSE(result->has_errors());
        const auto source = std::make_shared<const cppfrontier::source_text>(text);
        const auto scopes = std::make_shared<const cppfrontier::scope_model>(result->program);
        return [=] {
            const auto bindings =
                cppfrontier::declaration_bindings{result->program, *scopes, result->tokens, *source};
            CHECK_FALSE(bindings.all().empty());
        };
    };
    const auto [small, large] = test_support::least_seconds(run(500), run(2000));
    UNSCOPED_INFO(small << " s for size 500, " << large << " s for 2000");
    CHECK(large / small < 8);
}

TEST_CASE("generated members and the operands and qualifiers they name are bound in linear time",
          "[scaling][bindings]") {
    CHECK(growth([](int count) {
        auto text = std::string{"w: <T> type = { public v: T = (); }\n"
                                "tz: <T> type = { public inner: type == T; }\n"};
        for (auto index = 0; index < count; ++index) {
            const auto name = std::to_string(index);
            text += "s" + name + ": @value type = { public v: int = " + name + "; }\n";
            text += "a" + name + ": type == decltype(w<s" + name + ">().v);\n";
            text += "b" + name + ": type == tz<s" + name + ">::inner;\n";
            text += "c" + name + ": <T> concept = requires(t: T) { t.v; } && sizeof(T) > 0;\n";
        }
        return text + "main: () = { }\n";
    }, 60) < 8);
}

TEST_CASE("many namespaces declaring the same names are translated in linear time",
          "[scaling][hunt]") {
    // Each namespace's text names only its own `T` and `v`.
    CHECK(growth([](int count) {
        auto text = std::string{};
        for (auto index = 0; index < count; ++index) {
            const auto value = std::to_string(index);
            text += "n" + value + ": namespace = { T: type = { x: int = " + value +
                "; } v: int = " + value + "; f: (t: T) -> int = t.x + v; }\n";
        }
        return text + "main: () = { }\n";
    }, 250) < 8);
}

TEST_CASE("definitions that call a deduced function of a name many namespaces declare are "
          "ordered in linear time", "[scaling][declaration_order]") {
    // Each `g` waits only for the `f` its call binds to.
    CHECK(growth([](int count) {
        auto text = std::string{};
        for (auto index = 0; index < count; ++index) {
            text += "n" + std::to_string(index) + ": namespace = { g: () -> int = f(); f: () -> _ = " +
                std::to_string(index) + "; }\n";
        }
        return text + "main: () = { }\n";
    }, 400) < 8);
}

TEST_CASE("objects whose types name a constant of a name many namespaces declare are "
          "ordered in linear time", "[scaling][declaration_order]") {
    // Each `a` names only its own namespace's `k`.
    CHECK(growth([](int count) {
        auto text = std::string{};
        for (auto index = 0; index < count; ++index) {
            text += "n" + std::to_string(index) + ": namespace = { k: i32 == " +
                std::to_string(index) + "; a: std::array<int, k> = (); }\n";
        }
        return text + "main: () = { }\n";
    }, 400) < 8);
}

TEST_CASE("a namespace reopened many times is ordered in linear time",
          "[scaling][declaration_order]") {
    CHECK(growth([](int count) {
        auto text = std::string{};
        for (auto index = 0; index < count; ++index) {
            text += "n: namespace = { v" + std::to_string(index) + ": int = " +
                std::to_string(index) + "; }\n";
        }
        return text + "main: () = { }\n";
    }, 500) < 8);
}

TEST_CASE("a namespace of many types each holding a later one is ordered in linear time",
          "[scaling][declaration_order]") {
    CHECK(growth([](int count) {
        auto text = std::string{"n: namespace = {\n"};
        for (auto index = 0; index < count; ++index) {
            const auto n = std::to_string(index);
            text += "A" + n + ": type = { b: B" + n + " = (); }\nB" + n +
                ": type = { public x: int = " + n + "; }\n";
        }
        return text + "}\nmain: () = { }\n";
    }, 300) < 8);
}

TEST_CASE("types each holding the next with a bound defined late are ordered in linear time",
          "[scaling][declaration_order]") {
    CHECK(growth([](int count) {
        auto text = std::string{"#include <array>\n"};
        for (auto index = 0; index < count; ++index) {
            const auto n = std::to_string(index);
            text += "A" + n + ": type = { a: std::array<int, B::size()> = (); n: A" +
                std::to_string(index + 1) + " = (); f: (this) -> int = n.f() + 1; }\n";
        }
        return text + "A" + std::to_string(count) +
            ": type = { f: (this) -> int = 0; }\nB: type = { size: () -> int == sizeof(C); }\n"
            "C: type = { x: int = 0; }\nmain: () = { }\n";
    }, 200) < 8);
}

TEST_CASE("constants defined late, each named by a Cpp1 line, are ordered in linear time",
          "[scaling][declaration_order]") {
    CHECK(growth([](int count) {
        auto text = std::string{"t: type = { limit: () -> int == s::k + 1; }\nc0: int == t::limit();\n"};
        for (auto index = 1; index < count; ++index) {
            const auto n = std::to_string(index);
            text += "c" + n + ": int == c" + std::to_string(index - 1) + " + 1;\n" +
                "static_assert(c" + n + " > 0);\n";
        }
        return text + "s: type = { k: int == 3; }\nmain: () = { }\n";
    }, 300) < 8);
}

TEST_CASE("nested types each holding a type derived from their enclosing type are ordered in "
          "linear time", "[scaling][declaration_order]") {
    CHECK(growth([](int count) {
        auto text = std::string{"n: namespace = {\n"};
        for (auto index = 0; index < count; ++index) {
            const auto n = std::to_string(index);
            text += "O" + n + ": type = { I: type = { d: D" + n + " = (); } J: type = { i: I = (); } }\n" +
                "D" + n + ": type = { this: O" + n + " = (); m: int = 0; }\n";
        }
        return text + "}\nmain: () = { }\n";
    }, 150) < 8);
}

TEST_CASE("nested types each evaluating their type's function or holding the next are ordered in "
          "linear time", "[scaling][declaration_order]") {
    CHECK(growth([](int count) {
        auto text = std::string{"O: type = {\n    sz: () -> int == 2;\n"};
        for (auto index = 0; index < count; ++index) {
            const auto n = std::to_string(index);
            text += "    I" + n + ": type = { a: std::array<int, sz()> = (); b: I" +
                std::to_string(index + 1) + " = (); }\n";
        }
        return text + "    I" + std::to_string(count) + ": type = { }\n}\nmain: () = { }\n";
    }, 100) < 8);
}

TEST_CASE("nested constants each naming a constant of a chain in their enclosing type are decided "
          "in linear time", "[scaling][declaration_order]") {
    CHECK(growth([](int count) {
        auto outer = std::string{"O: type = {\n    c0: int == 1;\n"};
        auto inner = std::string{"    I: type = {\n"};
        for (auto index = 1; index <= count; ++index) {
            const auto n = std::to_string(index);
            outer += "    c" + n + ": int == c" + std::to_string(index - 1) + " + 1;\n";
            inner += "        e" + n + ": int == c" + n + " + O::c" + n + ";\n";
        }
        return outer + inner + "    }\n}\nmain: () = { }\n";
    }, 200) < 8);
}

TEST_CASE("many nested types each with a constant defined out of line are rendered in linear time",
          "[scaling][declaration_order]") {
    CHECK(growth([](int count) {
        auto text = std::string{"O: type = {\n"};
        for (auto index = 0; index < count; ++index) {
            const auto n = std::to_string(index);
            text += "    I" + n + ": type = { c: I" + n + " == (); }\n";
        }
        return text + "}\nmain: () = { }\n";
    }, 100) < 8);
}

TEST_CASE("members each naming a later alias and nested type are placed in linear time",
          "[scaling][declaration_order]") {
    CHECK(growth([](int count) {
        auto text = std::string{"O: type = {\n"};
        for (auto index = 0; index < count; ++index) {
            const auto n = std::to_string(index);
            const auto next = std::to_string(index + 1);
            text += "    m" + n + ": A" + next + " = ();\n    A" + n + ": type == std::pair<I" + n +
                ", int>;\n    I" + n + ": type = { k: int == " + n + "; v: A" + next + " = (); }\n";
        }
        const auto last = std::to_string(count);
        return text + "    A" + last + ": type == int;\n}\nmain: () = { }\n";
    }, 100) < 8);
}

TEST_CASE("a chain of using-directives is searched in linear time", "[scaling][hunt]") {
    // Each namespace nominates the one before; each call looks `g` up through all.
    CHECK(growth([](int count) {
        auto text = std::string{"n0: namespace = { g: () -> int = 0; }\n"};
        for (auto index = 1; index < count; ++index) {
            text += "n" + std::to_string(index) + ": namespace = { using n" +
                std::to_string(index - 1) + "::_; }\n";
        }
        auto calls = std::string{"0"};
        const auto last = "n" + std::to_string(count - 1) + "::g()";
        for (auto index = 0; index < 200; ++index) calls += " + " + last;
        return text + "main: () = { std::cout << " + calls + "; }\n";
    }, 500) < 8);
}

TEST_CASE("many Cpp1 lines are read into the Cpp1 model in linear time", "[scaling][hunt]") {
    CHECK(growth([](int count) {
        auto text = std::string{"#define PASTE(n) n##_t\n"};
        for (auto index = 0; index < count; ++index) {
            const auto n = std::to_string(index);
            text += "namespace ns" + n + " { struct s" + n + " { int v = " + n +
                "; }; constexpr int k" + n + " = " + n + "; }\n"
                "#if defined(F" + n + ")\nusing namespace ns" + n + ";\n#endif\n"
                "template<class T> struct box" + n + " { box" + n + "(T); /* box */ };\n"
                "template<class T> box" + n + "(T) -> box" + n + "<T>;\n";
        }
        return text + "main: () = { }\n";
    }, 400) < 8);
}

TEST_CASE("operator calls on operands of known types find their operators in linear time",
          "[scaling][declaration_order]") {
    // Each type's constexpr operators, called on its objects and members.
    CHECK(growth([](int count) {
        auto text = std::string{};
        for (auto index = 0; index < count; ++index) {
            const auto n = std::to_string(index);
            text += "V" + n + ": type = {\n    public x: int = 0;\n"
                "    operator=: (implicit out this, v: int) == { x = v; }\n"
                "    operator+: (this, o: V" + n + ") -> V" + n + " == x + o.x;\n}\n"
                "operator-: (a: V" + n + ", b: V" + n + ") -> int == a.x - b.x;\n"
                "k" + n + ": int == (V" + n + "(1) + V" + n + "(2)).x + (V" + n + "(3) - V" + n + "(1));\n";
        }
        return text + "main: () = { }\n";
    }, 300) < 8);
}

TEST_CASE("operator calls on operands of unknown types follow their operators in linear time",
          "[scaling][declaration_order]") {
    // Each `(a - a) - a` and `o << v.x` may call any `operator-` and
    // `operator<<`, each declared after its type.
    CHECK(growth([](int count) {
        auto text = std::string{};
        for (auto index = 0; index < count; ++index) {
            const auto n = std::to_string(index);
            text += "V" + n + ": type = { public x: int = 0; }\n"
                "operator-: (a: V" + n + ", b: V" + n + ") -> V" + n + " = a;\n"
                "operator<<: (inout o: std::ostream, v: V" + n + ") -> forward std::ostream = o << v.x;\n"
                "f" + n + ": (a: V" + n + ") -> V" + n + " = (a - a) - a;\n";
        }
        return text + "main: () = { }\n";
    }, 400) < 8);
}

TEST_CASE("a chain of type-scope constants each qualifying the next type is ordered in linear time",
          "[scaling][declaration_order]") {
    CHECK(growth([](int count) {
        auto text = std::string{};
        for (auto index = 0; index < count; ++index) {
            text += "T" + std::to_string(index) + ": type = { k: int == T" + std::to_string(index + 1) +
                "::k + 1; }\n";
        }
        return text + "T" + std::to_string(count) + ": type = { k: int == 0; }\nmain: () = { }\n";
    }, 400) < 8);
}

TEST_CASE("macros defined after the declarations that name them are checked in linear time",
          "[scaling][declaration_order]") {
    // Each type names a later macro, and each function in an `#if` and
    // naming a macro, defined after the Cpp1 lines.
    CHECK(growth([](int count) {
        auto text = std::string{};
        for (auto index = 0; index < count; ++index) {
            const auto n = std::to_string(index);
            text += "#define M" + n + "(x) (x + " + n + ")\n#if M" + n + "(1) > 0\nf" + n +
                ": () -> int = M" + n + "(2);\n#endif\nT" + n + ": type = { public x: int = W" + n +
                "; }\n#define W" + n + " " + n + "\ng" + n + ": () = { }\n";
        }
        return text + "main: () = { }\n";
    }, 300) < 8);
}

TEST_CASE("declarations naming names of Cpp1 lines before and after are ordered in linear time",
          "[scaling][declaration_order]") {
    // Each object names a qualified name and a word of the next Cpp1 line,
    // which names the object.
    CHECK(growth([](int count) {
        auto text = std::string{"#include <string>\n"};
        for (auto index = 0; index < count; ++index) {
            const auto n = std::to_string(index);
            const auto next = std::to_string(index + 1);
            text += "x" + n + ": std::string = std::to_string(w" + next + ");\n"
                "inline int w" + next + " = " + n + ";\ninline std::string s" + n + " = x" + n + ";\n";
        }
        return text + "main: () = { }\n";
    }, 300) < 8);
}

TEST_CASE("many member calls in a member function are decided in linear time",
          "[scaling][hunt]") {
    CHECK(growth([](int count) {
        return "g: (s: int, a: int) -> int = s + a;\n"
               "S: type = {\n"
               "    g: (this) -> int = 0;\n"
               "    h: <T> (this, a: T) -> T = a;\n"
               "    f: (this, x: int) -> int = {\n"
               "        y := 0;\n" +
            repeat("        y += x.g(1) + this.h<int>(y) + (x).g((y));\n", count) +
            "        return y;\n    }\n}\nmain: () = { }\n";
    }, 300) < 8);
}

TEST_CASE("Cpp1 lines naming a type with later free operators are ordered in linear time",
          "[scaling][declaration_order]") {
    // Lines that name `V` with no `+`, and many `operator+` of `V`.
    CHECK(growth([](int count) {
        auto text = std::string{};
        for (auto index = 0; index < count; ++index) {
            text += "inline int f" + std::to_string(index) + "(V v) { return v.x - 1; }\n";
        }
        text += "V: @struct type = { x: int = 0; }\n";
        for (auto index = 0; index < count; ++index) {
            const auto n = std::to_string(index);
            text += "W" + n + ": @struct type = { y: int = 0; }\n"
                "operator+: (a: V, b: W" + n + ") -> int = a.x + b.y;\n";
        }
        return text + "main: () = { }\n";
    }, 300) < 8);
}

TEST_CASE("many dependent names in the types and bodies of templates are qualified in linear time",
          "[scaling][hunt]") {
    CHECK(growth([](int count) {
        auto text = std::string{"outer: <T> type = {\n    inner: type = { v: int = 0; }\n"
                                "    make: () -> int = 1;\n}\n"};
        for (auto index = 0; index < count; ++index) {
            const auto name = "f" + std::to_string(index);
            text += name + ": <T> (x: T, n: int) -> decltype(x.size() + n.abs() + T::k) = {\n"
                "    a: outer<T>::inner = ();\n"
                "    return outer<T>::make() + T::g<int>() + a.v;\n}\n";
        }
        return text + "main: () = { }\n";
    }, 100) < 8);
}

TEST_CASE("many types naming nested types of a dependent base are qualified in linear time",
          "[scaling][hunt]") {
    CHECK(growth([](int count) {
        auto text = std::string{"b: <T> type = {\n    vt: type == T;\n}\n"};
        for (auto index = 0; index < count; ++index) {
            text += "s" + std::to_string(index) + ": <T> type = {\n    this: b<T> = ();\n"
                "    m: vt = 1;\n    items: std::vector<vt> = ();\n"
                "    f: (this, x: vt) -> vt = { y: vt = x; return y + m; }\n}\n";
        }
        return text + "main: () = { }\n";
    }, 100) < 8);
}

TEST_CASE("UFCS calls outside function bodies get their function objects in linear time",
          "[scaling][hunt]") {
    CHECK(growth([](int count) {
        auto text = std::string{};
        for (auto index = 0; index < count; ++index) {
            const auto n = std::to_string(index);
            text += "f" + n + ": (n: int) -> int == n;\n"
                "X" + n + ": <T> type = { g: (this, a: T = 1.f" + n + "(), b: T = 2.f0()) -> T = a + b; }\n";
        }
        return text + "main: () = { }\n";
    }, 150) < 8);
}

TEST_CASE("many nested function expressions with captures in a member function are checked in "
          "linear time", "[scaling][hunt]") {
    CHECK(growth([](int count) {
        return "S: type = {\n"
               "    m: int = 1;\n"
               "    get: (this) -> int = m;\n"
               "    f: (this, x: int) -> int = {\n"
               "        y := 0;\n" +
            repeat("        y += :() -> int = { z := x$; return :() -> int = z$ + 1;(); }();\n",
                   count) +
            "        return y + :() -> int = this.get() + this.m;();\n    }\n}\nmain: () = { }\n";
    }, 200) < 8);
}

TEST_CASE("declarations and function expressions that call UFCS function objects are ordered in linear time",
          "[scaling][hunt]") {
    CHECK(growth([](int count) {
        auto text = std::string{};
        for (auto index = 0; index < count; ++index) {
            const auto n = std::to_string(index);
            text += "f" + n + ": (n: int) -> int == n;\n"
                "g" + n + ": (a: int = 1.f" + n + "()) -> int = a;\n"
                "C" + n + ": <T> concept = 2.f" + n + "() == 2;\n"
                "X" + n + ": <T> type requires (3.f" + n + "() == 3) = {\n"
                "    k: (this, a: T = :() -> int = 4.f" + n + "() + 5.f0();()) -> T = a; }\n";
        }
        return text + "main: () = { }\n";
    }, 150) < 8);
}

TEST_CASE("types holding and naming later types through aliases and constants are laid out in linear time",
          "[scaling][hunt]") {
    CHECK(growth([](int count) {
        auto text = std::string{};
        for (auto index = 0; index < count; ++index) {
            const auto n = std::to_string(index);
            text += "A" + n + ": type = { public x: B" + n + " = (); k: int == B" + n + "::m + D" + n +
                "::k; f: (this) -> int == B" + n + "().v + x.v; }\n"
                "B" + n + ": type = { public v: int = 1; m: int == 2; }\n"
                "L" + n + ": type == A" + n + ";\n"
                "C" + n + ": type = { public a: L" + n + " = (); g: (this) -> int == a.f(); }\n"
                "D" + n + ": type = { k: int == 3; }\n"
                "k" + n + ": int == C" + n + "().g();\n";
        }
        return text + "main: () = { }\n";
    }, 100) < 8);
}

TEST_CASE("functions naming an overload set and types with template defaults are declared in linear time",
          "[scaling][hunt]") {
    CHECK(growth([](int count) {
        auto text = std::string{};
        for (auto index = 0; index < count; ++index) {
            const auto n = std::to_string(index);
            text += "h" + n + ": (k: int = f(T" + n + "())) -> int = k;\n"
                "G" + n + ": <X: type = T" + n + ", N: int = sizeof(T" + n + ")> type = { }\n"
                "C" + n + ": <X> concept = sizeof(X) > sizeof(T" + n + ") && std::is_same_v<X, T" + n + ">;\n"
                "T" + n + ": type = { }\n"
                "f: (x: T" + n + ") -> int = 1;\n";
        }
        return text + "main: () = { }\n";
    }, 100) < 8);
}

TEST_CASE("a signature with many alias template uses and sizeofs of operator calls is ordered in "
          "linear time", "[scaling][hunt]") {
    CHECK(growth([](int count) {
        auto text = std::string{"sum_t: <T> type == decltype(std::declval<T>() + std::declval<T>());\n"
                                "f: ("};
        for (auto index = 0; index < count; ++index) {
            const auto n = std::to_string(index);
            text += (index == 0 ? "" : ", ") + std::string{"a"} + n + ": sum_t<A>, b" + n +
                ": std::array<int, sizeof(a" + n + " + a" + n + ")>";
        }
        return text + ") = { }\n"
            "A: type = { }\n"
            "B: type = { }\n"
            "operator+: (a: A, b: A) -> B = { return (); }\n"
            "main: () = { }\n";
    }, 300) < 8);
}

TEST_CASE("the many members of a type template whose requires clause calls a UFCS function object "
          "are defined in linear time", "[scaling][hunt]") {
    CHECK(growth([](int count) {
        auto text = std::string{"sq: (n: int) -> int == n * n;\n"
                                "X: <T> type requires (2.sq() == 4) = {\n"
                                "    I: <U> type requires (3.sq() == 9) = {\n"};
        for (auto index = 0; index < count; ++index) {
            const auto n = std::to_string(index);
            text += "        f" + n + ": (this, a: T = " + n + ".sq()) -> T = a + 1.sq();\n";
        }
        text += "    }\n";
        for (auto index = 0; index < count; ++index) {
            const auto n = std::to_string(index);
            text += "    g" + n + ": (this, a: T = " + n + ".sq()) -> T = a;\n";
        }
        return text + "}\nmain: () = { }\n";
    }, 200) < 8);
}

TEST_CASE("a chain of comparisons that each could begin a template argument list is parsed in "
          "linear time", "[scaling][hunt]") {
    CHECK(growth([](int count) {
        const auto chain = repeat("a<", count) + "1";
        return "main: () = {\n    a := 1;\n    x := " + chain + ";\n    _ = " + chain + ";\n}\n";
    }, 500) < 8);
}

TEST_CASE("many headers including each other are read in linear time", "[scaling][headers]") {
    // Header `hN` declares a type and a function and includes `h(N/2)` and
    // `common`, so each is included many times and through diamonds.
    auto options = cppfrontier::translation_options{};
    options.read_file = [](const std::string& path) -> std::optional<std::string> {
        const auto name = std::filesystem::path{path}.stem().string();
        if (name == "common") return "common: type = { public n: int = 1; }\n";
        const auto number = std::stoi(name.substr(1));
        const auto id = std::to_string(number);
        return "#include \"h" + std::to_string(number / 2) + ".h2\"\n#include \"common.h2\"\n"
            "t" + id + ": type = { public c: common = (); }\nf" + id + ": (x: t" + id +
            ") -> int = x.c.n;\n";
    };
    CHECK(growth([](int count) {
        auto text = std::string{};
        for (auto index = 0; index < count; ++index) {
            text += "#include \"h" + std::to_string(index) + ".h2\"\n";
        }
        return text + "main: () = { x: t1 = (); _ = f1(x); }\n";
    }, 150, false, options) < 8);
}

TEST_CASE("a chain of headers with named results is read in linear time", "[scaling][headers]") {
    // Header `hN` includes `h(N-1)` and declares functions with named
    // results, so each avoids the names that those below it take. The
    // file includes each header in turn, so the chain grows past the
    // include depth limit while each header is read one level deep.
    auto options = cppfrontier::translation_options{};
    options.read_file = [](const std::string& path) -> std::optional<std::string> {
        const auto name = std::filesystem::path{path}.stem().string();
        const auto number = std::stoi(name.substr(1));
        const auto id = std::to_string(number);
        auto text = number == 0 ? std::string{}
                                : "#include \"h" + std::to_string(number - 1) + ".h2\"\n";
        for (auto index = 0; index < 5; ++index) {
            text += "g" + id + "_" + std::to_string(index) + ": () -> (a: int) = { a = 1; }\n";
        }
        return text;
    };
    CHECK(growth([](int count) {
        auto text = std::string{};
        for (auto index = 0; index < count; ++index) {
            text += "#include \"h" + std::to_string(index) + ".h2\"\n";
        }
        return text + "main: () -> (r: int) = { r = g0_0().a; }\n";
    }, 200, false, options) < 8);
}

TEST_CASE("a chain of member calls on a standard type is typed in linear time", "[scaling][hunt]") {
    CHECK(growth([](int count) {
        return "main: () = {\n    s: std::string = \"abc\";\n    t := s" + repeat(".substr(0)", count) +
            ";\n    std::cout << t << s;\n}\n";
    }, 3) < 8);
}

namespace {

// `count` strings each inserted into one vector of views.
auto view_insertions(int count) -> std::string {
    auto text = std::string{"main: () = {\n    v: std::vector<std::string_view> = ();\n"};
    for (auto index = 0; index < count; ++index) {
        const auto n = std::to_string(index);
        text += "    s" + n + ": std::string = \"x\";\n    v.push_back(s" + n + ");\n";
    }
    return text + "    std::cout << v.size();\n}\n";
}

}

TEST_CASE("many strings inserted into one container of views are analyzed in linear memory",
          "[scaling][hunt]") {
    // Each mention of `v` is a use of every string inserted into it, which
    // its mentions share one list of rather than each listing them again:
    // 800 insertions grow the peak resident memory by tens of megabytes,
    // where a list for each mention would take hundreds.
    const auto peak_kilobytes = [] {
        auto usage = rusage{};
        getrusage(RUSAGE_SELF, &usage);
        return usage.ru_maxrss;
    };
    const auto before = peak_kilobytes();
    CHECK_FALSE(cppfrontier::translator{}.translate_source(view_insertions(800)).has_errors());
    const auto grown = peak_kilobytes() - before;
    UNSCOPED_INFO("peak resident memory grew by " << grown << " KB");
    CHECK(grown < 150 * 1024);
    // Each string is followed through each later mention of `v`.
    CHECK(growth(view_insertions, 50) < 24);
}

TEST_CASE("a local holding many pointers written through many times is analyzed in quadratic time "
          "at most", "[scaling][hunt]") {
    // Each write through an element of `v` is assigned to every local `v`
    // points to, and each mention of `v` is a use of each of them and of
    // each string written, listed once, so the time may grow quadratically.
    CHECK(growth([](int count) {
        auto text = std::string{"book: @struct type = {\n"
                                "    names: std::vector<std::string_view> = ();\n"
                                "    add: (inout this, s: std::string) = names.push_back(s);\n}\n"
                                "main: () = {\n    v: std::vector<*book> = ();\n"};
        for (auto index = 0; index < count; ++index) {
            const auto n = std::to_string(index);
            text += "    b" + n + ": book = ();\n    v.push_back(b" + n + "&);\n";
        }
        for (auto index = 0; index < count; ++index) {
            const auto n = std::to_string(index);
            text += "    s" + n + ": std::string = \"x\";\n    v[" + n + "]*.add(s" + n + ");\n";
        }
        for (auto index = 0; index < count; ++index) {
            text += "    std::cout << b" + std::to_string(index) + ".names.size();\n";
        }
        return text + "}\n";
    }, 25) < 24);
}
