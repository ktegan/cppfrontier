#include <catch2/catch_all.hpp>
#include <cppfrontier/translator.hpp>

#include "../support/typed_translation.hpp"

#include <string>
#include <vector>

namespace {

using cppfrontier::diagnostic;

auto lines_of(const std::vector<diagnostic>& diagnostics, const std::string& code) -> std::vector<std::uint32_t> {
    auto result = std::vector<std::uint32_t>{};
    for (const auto& value : diagnostics) {
        if (value.code == code) result.push_back(value.span.begin.line);
    }
    return result;
}

}

TEST_CASE("a #pragma once is a warning in a .cpp2 file and not in a .h2 header", "[clang-diag]") {
    const auto source = std::string{"#pragma once\nsquare: (x: int) -> int = x * x;\n"};
    const auto main = cppfrontier::test::compile_phrased(source, {}, "square.cpp2");
    CHECK(main.diagnostics.empty());
    REQUIRE(main.elsewhere.size() == 1);
    CHECK(main.elsewhere.front().message == "#pragma once in main file");
    const auto header = cppfrontier::test::compile_phrased(source, {}, "square.h2");
    CHECK(header.diagnostics.empty());
    CHECK(header.elsewhere.empty());
}

TEST_CASE("a held move argument that the trait reports names the line of the holder's later use", "[clang-diag]") {
    const auto diagnostics = cppfrontier::test::compile_phrased(R"(take: (move w: std::vector<int>) = { _ = w.size(); }
main: () = {
    w: std::vector<int> = (1, 2, 3);
    p := w.data();
    take(w);
    n := 1;
    std::cout << n << p* << "\n";
}
)", {}).diagnostics;
    REQUIRE(diagnostics.size() == 1);
    CHECK(diagnostics.front().code == "move-argument-held");
    CHECK(diagnostics.front().span.begin.line == 5);
    CHECK(diagnostics.front().message ==
          "'w' is passed 'move' while 'p', which may refer to it, is used later, on line 7, so it is not moved - "
          "use 'p' before this call, or pass a copy");
}

TEST_CASE("each failing 'as' of one type pair is reported at its own line", "[clang-diag]") {
    const auto diagnostics = cppfrontier::test::compile_phrased(R"(main: () = {
    s: std::string = "a";
    _ = s as int;
    _ = s as int;
    f := :() = { _ = s$ as int; _ = s$ as int; };
    f();
    std::cout << s;
}
)", {}).diagnostics;
    CHECK(lines_of(diagnostics, "as-no-conversion") == std::vector<std::uint32_t>{3, 4, 5, 5});
}

TEST_CASE("Clang's warnings of undefined behavior are errors on Cpp2 lines and warnings on Cpp1 lines",
          "[clang-diag]") {
    const auto compiled = cppfrontier::test::compile_phrased(R"(int cpp1(int x) { return x << 40; }
no_value: (x: int) -> int = { std::cout << x; }
shifted: (x: int) -> int = x << 40;
in_range: (x: int) -> int = x << 31;
main: () -> int = cpp1(1) + no_value(1) + shifted(1) + in_range(1);
)", {});
    CHECK(lines_of(compiled.diagnostics, "undefined-behavior") == std::vector<std::uint32_t>{2, 3});
    REQUIRE(lines_of(compiled.diagnostics, "compiler-warning") == std::vector<std::uint32_t>{1});
    for (const auto& value : compiled.diagnostics) {
        CAPTURE(value.code, value.message);
        CHECK(value.severity == (value.span.begin.line == 1 ? cppfrontier::diagnostic_severity::warning
                                                            : cppfrontier::diagnostic_severity::error));
    }
}
