#include <catch2/catch_all.hpp>
#include <cppfrontier/translator.hpp>

#include "../support/typed_translation.hpp"

#include <initializer_list>
#include <string>
#include <string_view>
#include <vector>

namespace {

// The `narrowing-assignment` diagnostics of `source`'s translation with the
// typed checks, as "line:column message".
auto narrowings(const std::string& source, bool enabled = true, std::initializer_list<std::string_view> also = {})
    -> std::vector<std::string> {
    auto options = cppfrontier::translation_options{};
    if (enabled) REQUIRE(options.experiments.enable("integer-narrowing"));
    for (const auto name : also) REQUIRE(options.enable_experiment(name));
    const auto result = cppfrontier::test::translate_typed(source, options);
    auto found = std::vector<std::string>{};
    for (const auto& issue : result.diagnostics) {
        INFO(issue.code << ": " << issue.message);
        CHECK((issue.code == "narrowing-assignment" || issue.severity != cppfrontier::diagnostic_severity::error));
        if (issue.code == "narrowing-assignment") {
            const auto& at = issue.span.begin;
            found.push_back(std::to_string(at.line) + ":" + std::to_string(at.column) + " " + issue.message);
        }
    }
    return found;
}

}

TEST_CASE("integer-narrowing rejects an implicit integer conversion that can lose a value",
          "[experiments][integer-narrowing]") {
    const auto source = std::string{
        "#include <vector>\n"
        "take_size: (n: std::size_t) -> std::size_t = n;\n"
        "give: (u: u32) -> int = { return u; }\n"
        "main: () -> int = {\n"
        "    n: i64 = 5;\n"
        "    i: int = 0;\n"
        "    i = n;\n"
        "    i += n;\n"
        "    _ = take_size(i);\n"
        "    v: std::vector<int> = ();\n"
        "    v.reserve(i);\n"
        "    return i + give(7u) + v.ssize();\n"
        "}\n"};
    const auto expected = std::vector<std::string>{
        "3:34 'u' is of type u32, so converting it to integer type int implicitly narrows - write 'int(u)', "
        "which -checked-arithmetic checks, or 'unchecked_narrow<int>(u)'",
        "7:9 'n' is of type i64, so converting it to integer type int implicitly narrows - write 'int(n)', "
        "which -checked-arithmetic checks, or 'unchecked_narrow<int>(n)'",
        "8:5 'i += n' converts its result of type i64 to integer type int implicitly, which narrows - assign "
        "'int(i + n)', which -checked-arithmetic checks, or 'unchecked_narrow<int>(i + n)'",
        "9:19 'i' is of type int, so converting it to integer type u64 implicitly narrows - write 'u64(i)', "
        "which -checked-arithmetic checks, or 'unchecked_narrow<u64>(i)'",
        "11:15 'i' is of type int, so converting it to integer type std::size_t implicitly narrows - write "
        "'std::size_t(i)', which -checked-arithmetic checks, or 'unchecked_narrow<std::size_t>(i)'",
        "12:12 'i+give(7u)+v.ssize()' is of type i64, so converting it to integer type int implicitly narrows - "
        "write 'int(i+give(7u)+v.ssize())', which -checked-arithmetic checks, or "
        "'unchecked_narrow<int>(i+give(7u)+v.ssize())'",
    };
    const auto found = narrowings(source);
    for (const auto& line : found) INFO(line);
    CHECK(found == expected);
}

TEST_CASE("integer-narrowing accepts a fitting constant, an explicit conversion and a widening",
          "[experiments][integer-narrowing]") {
    const auto source = std::string{
        "take: (x: int) -> int = x;\n"
        "main: () -> int = {\n"
        "    N: i64 == 5;\n"
        "    n: i64 = 5;\n"
        "    i: int = 0;\n"
        "    i = N;\n"
        "    i = take(N);\n"
        "    i = int(n);\n"
        "    i = unchecked_narrow<int>(n);\n"
        "    n = i;\n"
        "    n += i;\n"
        "    u: u64 = 1u;\n"
        "    u = 2u * u;\n"
        "    i = i + 1;\n"
        "    return take(i) + int(n) + int(u);\n"
        "}\n"};
    CHECK(narrowings(source).empty());
}

TEST_CASE("integer-narrowing checks a compound result unless a checked-arithmetic helper stores it",
          "[experiments][integer-narrowing]") {
    const auto source = std::string{
        "main: () -> int = {\n"
        "    c: i8 = 1;\n"
        "    c += 1;\n"
        "    c <<= 2;\n"
        "    return c;\n"
        "}\n"};
    const auto expected = std::vector<std::string>{
        "3:5 'c += 1' converts its result of type int to integer type i8 implicitly, which narrows - assign "
        "'i8(c + 1)', which -checked-arithmetic checks, or 'unchecked_narrow<i8>(c + 1)'",
        "4:5 'c <<= 2' converts its result of type int to integer type i8 implicitly, which narrows - assign "
        "'i8(c << 2)', which -checked-arithmetic checks, or 'unchecked_narrow<i8>(c << 2)'",
    };
    CHECK(narrowings(source) == expected);
    CHECK(narrowings(source, true, {"checked-arithmetic"}).empty());
}

TEST_CASE("without integer-narrowing an implicit integer conversion is accepted",
          "[experiments][integer-narrowing]") {
    const auto source = std::string{
        "main: () -> int = {\n"
        "    n: i64 = 5;\n"
        "    i: int = 0;\n"
        "    i = n;\n"
        "    i += n;\n"
        "    return i;\n"
        "}\n"};
    CHECK(narrowings(source, false).empty());
}

TEST_CASE("integer-narrowing judges an unfixed enumeration by its values, not its underlying type",
          "[experiments][integer-narrowing]") {
    const auto source = std::string{
        "enum color { red, green };\n"
        "enum level { low = -1, high = 200 };\n"
        "enum big { huge = 3000000000u };\n"
        "enum fixed : unsigned long long { one = 1 };\n"
        "f: (c: color) -> int = { return c; }\n"
        "g: (c: color) -> i8 = { return c; }\n"
        "h: (l: level) -> i8 = { return l; }\n"
        "k: (l: level) -> i16 = { return l; }\n"
        "m: (b: big) -> int = { return b; }\n"
        "n: (x: fixed) -> int = { return x; }\n"};
    const auto expected = std::vector<std::string>{
        "7:32 'l' is of type level, so converting it to integer type i8 implicitly narrows - write 'i8(l)', "
        "which -checked-arithmetic checks, or 'unchecked_narrow<i8>(l)'",
        "9:31 'b' is of type big, so converting it to integer type int implicitly narrows - write 'int(b)', "
        "which -checked-arithmetic checks, or 'unchecked_narrow<int>(b)'",
        "10:33 'x' is of type fixed, so converting it to integer type int implicitly narrows - write 'int(x)', "
        "which -checked-arithmetic checks, or 'unchecked_narrow<int>(x)'",
    };
    const auto found = narrowings(source);
    for (const auto& line : found) INFO(line);
    CHECK(found == expected);
}
