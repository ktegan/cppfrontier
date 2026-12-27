#include <catch2/catch_all.hpp>
#include <cppfrontier/translator.hpp>

#include "../support/typed_translation.hpp"

#include <string>
#include <vector>

namespace {

using cppfrontier::diagnostic;

auto lines_of(const std::vector<cppfrontier::compiled_diagnostic>& diagnostics, const std::string& code) -> std::vector<std::uint32_t> {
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

TEST_CASE("a rephrased message quotes each name once, and a namespace as Clang names it", "[clang-diag]") {
    const auto diagnostics = cppfrontier::test::compile_phrased(R"(N: namespace = { a: int = 1; }
point: @struct type = { x: int; y: int; }
main: () = {
    _ = N::c;
    _ = ::zz;
    p: point = (1, 2);
    _ = p.xx;
    _ = std::strng();
}
)", {}).diagnostics;
    auto messages = std::vector<std::string>{};
    for (const auto& value : diagnostics) messages.push_back(value.message);
    CHECK(messages == std::vector<std::string>{"namespace 'N' has no member 'c'",
                                               "the global namespace has no member 'zz'",
                                               "'point' has no member 'xx'",
                                               "namespace 'std' has no member 'strng'; did you mean 'string'?"});
}

TEST_CASE("a call with the wrong number of arguments names what the function takes", "[clang-diag]") {
    const auto diagnostics = cppfrontier::test::compile_phrased(R"(void one(int x);
void most(int x, int y = 0);
void least(int x, int y, ...);
void either(int x); void either(int x, int y, int z);
template <typename T> void first(T x, int y = 0);
main: () = {
    one();
    most(1, 2, 3);
    least(1);
    either(1, 2);
    first();
}
)", {}).diagnostics;
    auto messages = std::vector<std::string>{};
    for (const auto& value : diagnostics) messages.push_back(value.message);
    CHECK(messages == std::vector<std::string>{"'one' takes 1 argument, but this call passes 0",
                                               "'most' takes at most 2 arguments, but this call passes 3",
                                               "'least' takes at least 2 arguments, but this call passes 1",
                                               "'either' takes 1 or 3 arguments, but this call passes 2",
                                               "'first' takes at least 1 argument, but this call passes 0"});
}

TEST_CASE("a constructor count mismatch is named only when no candidate takes that many arguments",
          "[clang-diag]") {
    const auto diagnostics = cppfrontier::test::compile_phrased(R"(struct two { two(int& x, int& y); };
struct one { one(int x); };
main: () = {
    a: two = (1, 2);
    b: one = (1, 2);
}
)", {}).diagnostics;
    auto messages = std::vector<std::string>{};
    for (const auto& value : diagnostics) messages.push_back(value.message);
    CHECK(messages == std::vector<std::string>{"no constructor of 'two' accepts these arguments",
                                               "'one' cannot be constructed from 2 arguments; its constructors "
                                               "take 1 argument"});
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

TEST_CASE("Clang's warnings of undefined behavior are undefined-behavior warnings on Cpp2 lines",
          "[clang-diag]") {
    const auto compiled = cppfrontier::test::compile_phrased(R"(int cpp1(int x) { return x << 40; }
no_value: (x: int) -> std::string = { std::cout << x; }
shifted: (x: int) -> int = x << 40;
in_range: (x: int) -> int = x << 31;
main: () -> int = cpp1(1) + no_value(1).ssize() + shifted(1) + in_range(1);
)", {});
    CHECK(lines_of(compiled.diagnostics, "undefined-behavior") == std::vector<std::uint32_t>{2, 3});
    REQUIRE(lines_of(compiled.diagnostics, "compiler-warning") == std::vector<std::uint32_t>{1});
    for (const auto& value : compiled.diagnostics) {
        CAPTURE(value.code, value.message);
        CHECK(value.severity == cppfrontier::diagnostic_severity::warning);
    }
}

TEST_CASE("a generated defaulted member and a void return written as an alias give no warning", "[clang-diag]") {
    const auto compiled = cppfrontier::test::compile_phrased(R"(B: type = { v: int; operator=: (out this, x: int) = { v = x; } }
t: type = { this: B; using B::operator=; }
g: <T: type> () -> std::void_t<T> = { }
v: @value type = { p: std::unique_ptr<int> = (); }
main: () = { _ = :t = (1); g<int>(); }
)", {});
    for (const auto& value : compiled.diagnostics) UNSCOPED_INFO(value.message);
    CHECK(compiled.diagnostics.empty());
    const auto cpp1 = cppfrontier::test::compile_phrased(
        "struct A { A(A const&) = default; std::unique_ptr<int> p; };\nmain: () = { }\n", {});
    CHECK(cpp1.diagnostics.size() + cpp1.elsewhere.size() == 1);
}
