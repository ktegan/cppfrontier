#include <catch2/catch_all.hpp>
#include <cppfrontier/translator.hpp>

#include <ctime>
#include <string>

namespace {

// The processor time translating `source(4 * size)` takes over the time
// `source(size)` takes: about 4 for a linear pass, 16 for a quadratic one.
// With `too_deep`, both sources are nested too deep.
template<class Source>
auto growth(Source source, int size, bool too_deep = false) -> double {
    const auto seconds = [&](int count) {
        const auto text = source(count);
        const auto start = std::clock();
        const auto result = cppfrontier::translator{}.translate_source(text);
        const auto elapsed = static_cast<double>(std::clock() - start) / CLOCKS_PER_SEC;
        if (too_deep) {
            REQUIRE(result.diagnostics.size() == 1);
            CHECK(result.diagnostics.front().code == "nesting-too-deep");
        }
        else {
            CHECK_FALSE(result.has_errors());
        }
        return elapsed;
    };
    const auto small = seconds(size);
    const auto large = seconds(4 * size);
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

TEST_CASE("a chain of UFCS calls is rejected in linear time", "[scaling][hunt]") {
    CHECK(growth([](int count) {
        return "g: (x: int) -> int = x + 1;\nmain: () = { x := 1; std::cout << x" +
            repeat(".g()", count) + "; }\n";
    }, 600, true) < 8);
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

// Chains of declarations each defined ahead of the one before are at most
// `max_nesting_depth` long, so these chains are of 50.
TEST_CASE("chains of types each holding the next are ordered in linear time",
          "[scaling][hunt]") {
    CHECK(growth([](int count) {
        auto text = std::string{};
        for (auto index = 0; index < count; ++index) {
            text += "T" + std::to_string(index) + ": type = { public t: T" +
                std::to_string(index + 1) + " = (); }\n";
            if (index % 50 == 49) text += "T" + std::to_string(++index) + ": type = { }\n";
        }
        return text + "T" + std::to_string(count) + ": type = { }\nmain: () = { }\n";
    }, 150) < 8);
}

TEST_CASE("a name of many qualifiers is resolved in linear time", "[scaling][hunt]") {
    CHECK(growth([](int count) {
        return "f: (x: A" + repeat("::A", count) + ") = { _ = A" + repeat("::A", count) +
            "; }\nmain: () = { }\n";
    }, 1000) < 8);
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
            if (index % 50 == 49) text += "k" + std::to_string(++index) + ": int == 0;\n";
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
            if (index % 50 == 49) {
                text += "C" + std::to_string(++index) + ": <T> concept = sizeof(T) > limit;\n";
            }
        }
        return text + "C" + std::to_string(count) +
            ": <T> concept = sizeof(T) > limit;\nsize_of_int: () -> std::size_t == sizeof(int);\n"
            "limit: std::size_t == size_of_int();\nmain: () = { }\n";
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
