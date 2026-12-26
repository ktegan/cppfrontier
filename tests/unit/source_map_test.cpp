#include <catch2/catch_all.hpp>

#include <cppfrontier/source.hpp>
#include <cppfrontier/translator.hpp>
#include "test_support.hpp"

#include <algorithm>
#include <charconv>
#include <filesystem>
#include <map>
#include <set>
#include <string>
#include <vector>

namespace {

struct directive final {
    std::uint32_t line = 0;
    bool names_file = false;
};

// The `#line` directive on `text`, if it is one.
auto parse_directive(std::string_view text) -> std::optional<directive> {
    if (!text.starts_with("#line ")) return std::nullopt;
    auto number = std::uint32_t{0};
    const auto parsed = std::from_chars(text.data() + 6, text.data() + text.size(), number);
    if (parsed.ec != std::errc{}) return std::nullopt;
    return directive{number, parsed.ptr != text.data() + text.size()};
}

auto split_lines(std::string_view text) -> std::vector<std::string_view> {
    auto lines = std::vector<std::string_view>{};
    while (!text.empty()) {
        const auto newline = text.find('\n');
        lines.push_back(text.substr(0, newline));
        text.remove_prefix(newline == std::string_view::npos ? text.size() : newline + 1);
    }
    return lines;
}

// Checks `result`'s source map against its `#line` directives, and against
// `clean`, the same translation without them.
auto check_source_map(const std::string& name, std::uint32_t source_lines,
                      const cppfrontier::translation_result& result,
                      const cppfrontier::translation_result& clean) -> void {
    CAPTURE(name);
    const auto lines = split_lines(result.cpp1);
    // A file without Cpp2 is copied, line for line.
    if (std::none_of(lines.begin(), lines.end(), [](auto line) { return parse_directive(line); })) {
        CHECK(result.source_map.size() == lines.size());
        for (const auto& [generated, original] : result.source_map) {
            CHECK(generated.line == original.line);
        }
        CHECK(clean.cpp1 == result.cpp1);
        return;
    }
    auto mapped = std::map<std::uint32_t, std::uint32_t>{};
    auto previous = std::uint32_t{0};
    for (const auto& [generated, original] : result.source_map) {
        CAPTURE(generated.line, original.line);
        // Each generated line maps once, in order, to a valid source line.
        CHECK(generated.line > previous);
        CHECK(generated.line <= lines.size());
        CHECK(original.line >= 1);
        CHECK(original.line <= source_lines);
        previous = generated.line;
        mapped[generated.line] = original.line;
    }

    // A mapped line is where the `#line` directives place it, and the first
    // line of each chunk is mapped. A directive without a file name changes
    // the line that follows it; it may go back, as for a `next` clause, even
    // before the chunk's first line, to a member's declared initializer that
    // a function copies.
    auto implied = std::uint32_t{0};
    auto starts_chunk = false;
    auto stripped = std::vector<std::uint32_t>{};
    for (std::uint32_t index = 0; index < lines.size(); ++index) {
        const auto generated = index + 1;
        CAPTURE(generated, lines[index]);
        if (const auto found = parse_directive(lines[index])) {
            CHECK_FALSE(mapped.contains(generated));
            if (found->names_file) {
                starts_chunk = true;
            }
            else {
                CHECK(found->line >= 1);
                CHECK(found->line != implied);
            }
            implied = found->line;
            continue;
        }
        const auto entry = mapped.find(generated);
        if (starts_chunk) CHECK(entry != mapped.end());
        starts_chunk = false;
        if (entry != mapped.end()) {
            CHECK(entry->second == implied);
            stripped.push_back(entry->second);
        }
        else {
            // Only blank lines, comments and directives have no source line.
            const auto text = lines[index].substr(std::min(lines[index].find_first_not_of(" \t"), lines[index].size()));
            CHECK((text.empty() || text.starts_with("//") || text.starts_with("#") || text == "module;"));
            stripped.push_back(0);
        }
        if (implied != 0) ++implied;
    }

    // Without `#line` directives, the output and map are the same lines.
    auto expected = std::string{};
    for (const auto line : lines) {
        if (!parse_directive(line)) expected += std::string{line} + "\n";
    }
    CHECK(clean.cpp1 == expected);
    auto clean_mapped = std::vector<std::uint32_t>(stripped.size());
    for (const auto& [generated, original] : clean.source_map) {
        REQUIRE(generated.line >= 1);
        REQUIRE(generated.line <= clean_mapped.size());
        clean_mapped[generated.line - 1] = original.line;
    }
    CHECK(clean_mapped == stripped);
}

auto translate(const std::string& source, bool line_directives)
    -> cppfrontier::translation_result {
    auto options = cppfrontier::translation_options{};
    options.line_directives = line_directives;
    return cppfrontier::translator{}.translate({.source = source, .path = "input.cpp2"}, options);
}

}

TEST_CASE("source maps place statements and members on their lines", "[source-map]") {
    const auto source = std::string{
        "base: type = { f: (virtual this) = { } }\n"   // 1
        "derived: type = {\n"                          // 2
        "    name: std::string;\n"                     // 3
        "    this: base = ();\n"                       // 4
        "    operator=: (out this, n: std::string) = {\n"  // 5
        "        name = n;\n"                          // 6
        "    }\n"                                      // 7
        "    g: (this) -> int = {\n"                   // 8
        "        x := 1; y := 2;\n"                    // 9
        "        return x + y;\n"                      // 10
        "    }\n"                                      // 11
        "}\n"};                                        // 12
    const auto result = translate(source, true);
    REQUIRE_FALSE(result.has_errors());
    const auto lines = split_lines(result.cpp1);
    const auto line_of = [&](std::string_view text) -> std::uint32_t {
        for (std::uint32_t index = 0; index < lines.size(); ++index) {
            if (lines[index].find(text) == std::string_view::npos) continue;
            for (const auto& [generated, original] : result.source_map) {
                if (generated.line == index + 1) return original.line;
            }
            return 0;
        }
        return 0;
    };
    // The members of `derived` follow its base helper.
    CHECK(line_of("derived(cpp2::impl::in<std::string> n);") == 5);
    CHECK(line_of("auto g() const& -> int;") == 8);
    CHECK(line_of("auto derived::g() const& -> int") == 8);
    // Statements that share a line keep it.
    CHECK(line_of("auto x = 1;") == 9);
    CHECK(line_of("auto y = 2;") == 9);
    CHECK(line_of("return cpp2::move(x) + cpp2::move(y);") == 10);

    check_source_map("example", 12, result, translate(source, false));
}

TEST_CASE("source maps follow #line directives that go back", "[source-map]") {
    const auto source = std::string{
        "f: (v: std::vector<int>) -> int = { n := v.ssize(); return v[0] + n; }\n"  // 1
        "main: () = {\n"                               // 2
        "    i := 0;\n"                                // 3
        "    for (1, 2) next i++ do (e) {\n"           // 4
        "        i += e;\n"                            // 5
        "    }\n"                                      // 6
        "    std::cout << i;\n"                        // 7
        "}\n"};                                        // 8
    const auto result = translate(source, true);
    REQUIRE_FALSE(result.has_errors());
    const auto lines = split_lines(result.cpp1);
    const auto line_of = [&](std::string_view text) -> std::uint32_t {
        for (std::uint32_t index = 0; index < lines.size(); ++index) {
            if (lines[index].find(text) == std::string_view::npos) continue;
            for (const auto& [generated, original] : result.source_map) {
                if (generated.line == index + 1) return original.line;
            }
            return 0;
        }
        return 0;
    };
    CHECK(line_of("auto n = CPP2_UFCS(ssize)(v)();") == 1);
    CHECK(line_of("return CPP2_ASSERT_IN_BOUNDS_LITERAL(v, 0) + cpp2::move(n);") == 1);
    CHECK(line_of("i += e;") == 5);
    CHECK(line_of("++i;") == 4);
    CHECK(line_of("std::cout << cpp2::move(i);") == 7);

    check_source_map("next clause", 8, result, translate(source, false));
}

TEST_CASE("source maps place data members and code after function expressions",
          "[source-map]") {
    const auto source = std::string{
        "S: type = {\n"                                // 1
        "    public a: int = 1;\n"                     // 2
        "\n"                                           // 3
        "    public b: int = 2;\n"                     // 4
        "    f: (this) -> int = a;\n"                  // 5
        "    public c: int = 3;\n"                     // 6
        "}\n"                                          // 7
        "main: () = {\n"                               // 8
        "    f := :(x: int) -> int = {\n"              // 9
        "        y := x + 1;\n"                        // 10
        "        return y;\n"                          // 11
        "    };\n"                                     // 12
        "    a := f(1);\n"                             // 13
        "    std::cout << a;\n"                        // 14
        "}\n"};                                        // 15
    const auto result = translate(source, true);
    REQUIRE_FALSE(result.has_errors());
    const auto lines = split_lines(result.cpp1);
    const auto line_of = [&](std::string_view text) -> std::uint32_t {
        for (std::uint32_t index = 0; index < lines.size(); ++index) {
            if (lines[index].find(text) == std::string_view::npos) continue;
            for (const auto& [generated, original] : result.source_map) {
                if (generated.line == index + 1) return original.line;
            }
            return 0;
        }
        return 0;
    };
    CHECK(line_of("int a {1};") == 2);
    CHECK(line_of("int b {2};") == 4);
    CHECK(line_of("int c {3};") == 6);
    CHECK(line_of("auto y = x + 1;") == 10);
    CHECK(line_of("auto a = cpp2::move(f)(1);") == 13);
    CHECK(line_of("std::cout << cpp2::move(a);") == 14);

    check_source_map("function expression", 15, result, translate(source, false));
}

TEST_CASE("source maps agree with #line directives for the upstream corpus",
          "[source-map][upstream]") {
    const auto directory = std::filesystem::path{CPPFRONTIER_UPSTREAM_DIR} / "regression-tests";
    auto requests = std::vector<cppfrontier::file_request>{};
    auto names = std::vector<std::string>{};
    auto line_counts = std::vector<std::uint32_t>{};
    for (const auto& entry : std::filesystem::directory_iterator{directory}) {
        const auto name = entry.path().filename().string();
        // They use assignments or `x++` as values or name a parameter in a
        // function expression without capturing it, which cppfrontier rejects;
        // the corpus check rewrites them (tools/upstream-rewrites.pl).
        static const auto rewritten = std::set<std::string>{
            "pure2-last-use.cpp2", "pure2-types-order-independence-and-nesting.cpp2",
            "mixed-parameter-passing.cpp2", "mixed-parameter-passing-with-forward.cpp2",
            "mixed-postfix-expression-custom-formatting.cpp2"};
        if (rewritten.contains(name)) continue;
        if (entry.path().extension() != ".cpp2" || name.ends_with("-error.cpp2")) continue;
        const auto source = test_support::read_file(entry.path());
        line_counts.push_back(static_cast<std::uint32_t>(
            cppfrontier::source_text::from_bytes(source).lines().size()));
        names.push_back(name);
        for (const auto line_directives : {true, false}) {
            auto options = cppfrontier::translation_options{};
            options.line_directives = line_directives;
            requests.push_back({requests.size(), {.source = source, .path = name}, std::move(options)});
        }
    }
    REQUIRE(names.size() > 100);
    const auto results = cppfrontier::parallel_translator{}.translate_files(requests);
    for (std::size_t index = 0; index < names.size(); ++index) {
        const auto& result = results[2 * index].translation;
        CAPTURE(names[index]);
        REQUIRE_FALSE(result.has_errors());
        check_source_map(names[index], line_counts[index], result,
                         results[2 * index + 1].translation);
    }
}

TEST_CASE("source maps place the types of a namespace on their lines",
          "[source-map][review]") {
    const auto source = std::string{
        "N: namespace = {\n"                           // 1
        "\n"                                           // 2
        "    P: type = {\n"                            // 3
        "\n"                                           // 4
        "        public a: int = 0;\n"                 // 5
        "    }\n"                                      // 6
        "    Q: type = {\n"                            // 7
        "\n"                                           // 8
        "        public b: int = 0;\n"                 // 9
        "    }\n"                                      // 10
        "}\n"};                                        // 11
    const auto result = translate(source, true);
    REQUIRE_FALSE(result.has_errors());
    const auto lines = split_lines(result.cpp1);
    const auto line_of = [&](std::string_view text) -> std::uint32_t {
        for (std::uint32_t index = 0; index < lines.size(); ++index) {
            if (lines[index].find(text) == std::string_view::npos) continue;
            for (const auto& [generated, original] : result.source_map) {
                if (generated.line == index + 1) return original.line;
            }
            return 0;
        }
        return 0;
    };
    CHECK(line_of("struct P {") == 3);
    CHECK(line_of("int a {0};") == 5);
    CHECK(line_of("struct Q {") == 7);
    CHECK(line_of("int b {0};") == 9);

    check_source_map("namespace types", 11, result, translate(source, false));
}

TEST_CASE("#line directives escape the source path", "[source-map][hunt]") {
    auto options = cppfrontier::translation_options{};
    const auto result = cppfrontier::translator{}.translate({.source = "main: () = { }\n", .path = "C:\\dir\\a\"b.cpp2"}, options);
    REQUIRE_FALSE(result.has_errors());
    CHECK(result.cpp1.find("#line 1 \"C:\\\\dir\\\\a\\\"b.cpp2\"\n") != std::string::npos);
}

TEST_CASE("a function with named returns is declared on its source line", "[source-map][hunt]") {
    const auto source = std::string{
        "\n"                                                     // 1
        "f: (x: int) -> (a: int, b: int) = { a = x; b = x; }\n"  // 2
        "\n"                                                     // 3
        "A: type = {\n"                                          // 4
        "\n"                                                     // 5
        "    g: (this) -> (r: int) = { r = 1; }\n"               // 6
        "}\n"                                                    // 7
        "main: () = { }\n"};                                     // 8
    const auto result = translate(source, true);
    REQUIRE_FALSE(result.has_errors());
    const auto lines = split_lines(result.cpp1);
    // The source lines of the generated lines that contain `text`.
    const auto lines_of = [&](std::string_view text) {
        auto found = std::vector<std::uint32_t>{};
        for (const auto& [generated, original] : result.source_map) {
            if (lines[generated.line - 1].find(text) != std::string_view::npos) {
                found.push_back(original.line);
            }
        }
        return found;
    };
    CHECK(lines_of("auto f(") == std::vector<std::uint32_t>{2, 2});
    CHECK(lines_of("auto g(") == std::vector<std::uint32_t>{6});
    CHECK(lines_of("auto A::g(") == std::vector<std::uint32_t>{6});
    check_source_map("named returns", 8, result, translate(source, false));
}

TEST_CASE("generated lines past a declaration's end are on its last line", "[source-map]") {
    const auto source = std::string{
        "shape: @union type = {\n"        // 1
        "    side: int;\n"                // 2
        "    name: std::string;\n"        // 3
        "}\n"                             // 4
        "N: namespace = {\n"              // 5
        "    pair: type = {\n"            // 6
        "        a: int; operator=: (out this, x: int) = { a = x; }\n"  // 7
        "    }\n"                         // 8
        "}\n"                             // 9
        "after: () -> int = 1;\n"};       // 10
    const auto result = translate(source, true);
    REQUIRE_FALSE(result.has_errors());
    const auto lines = split_lines(result.cpp1);
    auto returns = 0;
    for (const auto& [generated, original] : result.source_map) {
        const auto text = lines[generated.line - 1];
        CAPTURE(generated.line, original.line, text);
        if (text.find("return *this;") != std::string_view::npos) ++returns;
        CHECK((original.line == 10) == (text.find("after") != std::string_view::npos));
    }
    CHECK(returns > 0);
    check_source_map("past the end", 10, result, translate(source, false));
}

TEST_CASE("the members generated in a type body are on the type's line", "[source-map][hunt]") {
    const auto source = std::string{
        "thing: type = {\n"            // 1
        "    public v: int = 0;\n"     // 2
        "}\n"                          // 3
        "point: @value type = {\n"     // 4
        "    public t: int = 0;\n"     // 5
        "}\n"                          // 6
        "main: () = {\n"               // 7
        "    p: point = ();\n"         // 8
        "}\n"};                        // 9
    const auto result = translate(source, true);
    REQUIRE_FALSE(result.has_errors());
    const auto lines = split_lines(result.cpp1);
    const auto lines_of = [&](std::string_view text) {
        auto found = std::vector<std::uint32_t>{};
        for (const auto& [generated, original] : result.source_map) {
            if (lines[generated.line - 1].find(text) != std::string_view::npos) {
                found.push_back(original.line);
            }
        }
        return found;
    };
    CHECK(lines_of("thing() = default;") == std::vector<std::uint32_t>{1});
    CHECK(lines_of("thing(thing const&) = delete;") == std::vector<std::uint32_t>{1});
    CHECK(lines_of("auto operator=(thing const&)") == std::vector<std::uint32_t>{1});
    CHECK(lines_of("int t {0};") == std::vector<std::uint32_t>{5});
    CHECK(lines_of("operator<=>") == std::vector<std::uint32_t>{4});
    CHECK(lines_of("point() = default;") == std::vector<std::uint32_t>{4});
    CHECK(lines_of("point([[maybe_unused]] point&& that) noexcept = default;") ==
          std::vector<std::uint32_t>{4});
    CHECK(lines_of("point p {};") == std::vector<std::uint32_t>{8});
    check_source_map("generated members", 9, result, translate(source, false));
}

TEST_CASE("the parameters of a signature that spans lines are on their lines",
          "[source-map][hunt]") {
    const auto source = std::string{
        "f: (a: int,\n"                       // 1
        "   b: std::string,\n"                // 2
        "   c: int) -> int = {\n"             // 3
        "    return a + c;\n"                 // 4
        "}\n"                                 // 5
        "T: type = {\n"                       // 6
        "    g: (this,\n"                     // 7
        "        x: int)\n"                   // 8
        "        pre(x > 0)\n"                // 9
        "        = x + 1;\n"                  // 10
        "}\n"                                 // 11
        "main: () = {\n"                      // 12
        "    h := :(p: int,\n"                // 13
        "           q: int) -> int = p + q;\n" // 14
        "    _ = h(1, 2);\n"                  // 15
        "}\n"};                               // 16
    const auto result = translate(source, true);
    REQUIRE_FALSE(result.has_errors());
    const auto lines = split_lines(result.cpp1);
    const auto lines_of = [&](std::string_view text) {
        auto found = std::vector<std::uint32_t>{};
        for (const auto& [generated, original] : result.source_map) {
            if (lines[generated.line - 1].find(text) != std::string_view::npos) {
                found.push_back(original.line);
            }
        }
        return found;
    };
    CHECK(lines_of("auto f(") == std::vector<std::uint32_t>{1, 1});
    CHECK(lines_of("std::string> b,") == std::vector<std::uint32_t>{2, 2});
    CHECK(lines_of("int> c)") == std::vector<std::uint32_t>{3, 3});
    CHECK(lines_of("return a + c;") == std::vector<std::uint32_t>{4});
    CHECK(lines_of("int> x)") == std::vector<std::uint32_t>{8, 8});
    CHECK(lines_of("report_violation") == std::vector<std::uint32_t>{9});
    CHECK(lines_of("return x + 1;") == std::vector<std::uint32_t>{10});
    CHECK(lines_of("int> q)") == std::vector<std::uint32_t>{14});
    CHECK(lines_of("(h)(1, 2));") == std::vector<std::uint32_t>{15});
    check_source_map("multi-line signatures", 16, result, translate(source, false));
}

TEST_CASE("an inspect's subject, guards and values are on their lines", "[source-map][hunt]") {
    const auto source = std::string{
        "v: (n: int) -> int = n;\n"                // 1
        "main: () = {\n"                           // 2
        "    x := 1;\n"                            // 3
        "    a := inspect (x\n"                    // 4
        "        + v(5))\n"                        // 5
        "        -> int {\n"                       // 6
        "        is 2 = v(7)\n"                    // 7
        "            + v(8);\n"                    // 8
        "        is _ =\n"                         // 9
        "            v(10);\n"                     // 10
        "    } + inspect x -> int {\n"             // 11
        "        is int as n\n"                    // 12
        "            if n > v(13) = v(13) + 1;\n"  // 13
        "        is _ = v(14); } + v(14);\n"       // 14
        "    _ = a + v(15);\n"                     // 15
        "}\n"};                                    // 16
    auto options = cppfrontier::translation_options{};
    const auto result = cppfrontier::translator{}.translate({.source = source, .path = "input.cpp2"}, options);
    REQUIRE_FALSE(result.has_errors());
    const auto lines = split_lines(result.cpp1);
    const auto lines_of = [&](std::string_view text) {
        auto found = std::vector<std::uint32_t>{};
        for (const auto& [generated, original] : result.source_map) {
            if (lines[generated.line - 1].find(text) != std::string_view::npos) {
                found.push_back(original.line);
            }
        }
        return found;
    };
    // The subject's type, the unevaluated copy of each value and the value
    // itself are each on the lines of the source, as is the text after an
    // inspect on its last line.
    CHECK(lines_of("v(5)") == std::vector<std::uint32_t>{5, 5});
    CHECK(lines_of("v(7)") == std::vector<std::uint32_t>{7, 7});
    CHECK(lines_of("v(8)") == std::vector<std::uint32_t>{8, 8});
    CHECK(lines_of("v(10)") == std::vector<std::uint32_t>{10});
    CHECK(lines_of("v(13)") == std::vector<std::uint32_t>{13});
    CHECK(lines_of("v(14)") == std::vector<std::uint32_t>{14, 14});
    CHECK(lines_of("v(15)") == std::vector<std::uint32_t>{15});
    options.line_directives = false;
    check_source_map("inspect lines", 16, result,
                     cppfrontier::translator{}.translate_source(source, options));
}

TEST_CASE("an inspect in a macro argument has no line directive there", "[source-map][hunt]") {
    // A `#line` in a macro argument is undefined: the one back to the
    // inspect's last line follows the macro call.
    const auto source = std::string{
        "v: (n: int) -> int = n;\n"            // 1
        "main: () = {\n"                       // 2
        "    xs: std::vector<int> = (1, 2);\n" // 3
        "    x := 1;\n"                        // 4
        "    a := xs[inspect (x\n"             // 5
        "        + v(6)) -> int {\n"           // 6
        "        is 1 = 0;\n"                  // 7
        "        is _ = 1; }] + v(8);\n"       // 8
        "    b := 6 / inspect (x\n"            // 9
        "        + v(10)) -> int {\n"          // 10
        "        is _ = 3; } + v(11);\n"       // 11
        "    _ = a + b + v(12);\n"             // 12
        "}\n"};                                // 13
    const auto result = translate(source, true);
    REQUIRE_FALSE(result.has_errors());
    const auto lines = split_lines(result.cpp1);
    const auto lines_of = [&](std::string_view text) {
        auto found = std::vector<std::uint32_t>{};
        for (const auto& [generated, original] : result.source_map) {
            if (lines[generated.line - 1].find(text) != std::string_view::npos) {
                found.push_back(original.line);
            }
        }
        return found;
    };
    INFO(result.cpp1);
    CHECK(result.cpp1.find("}((x\n        + v(6)))))\n#line 8\n") != std::string::npos);
    CHECK(result.cpp1.find("\n        + v(10)))))\n#line 11\n") != std::string::npos);
    CHECK(lines_of("v(8)") == std::vector<std::uint32_t>{8});
    CHECK(lines_of("v(11)") == std::vector<std::uint32_t>{11});
    CHECK(lines_of("v(12)") == std::vector<std::uint32_t>{12});
    check_source_map("inspect in a macro argument", 13, result, translate(source, false));
}

TEST_CASE("a lambda in a macro argument has no line directive there", "[source-map][hunt]") {
    // The lambda's lines have no `#line`; one after the macro call goes back
    // to its line.
    const auto source = std::string{
        "v: (n: int) -> int = n;\n"            // 1
        "main: () = {\n"                       // 2
        "    xs: std::vector<int> = (1, 2);\n" // 3
        "    x := 0;\n"                        // 4
        "    a := xs[:(i) -> int = {\n"        // 5
        "        if i > 1 { return v(6); }\n"  // 6
        "        return i;\n"                  // 7
        "    }(x)] + v(8);\n"                  // 8
        "    b := 6 / :(i) -> int = {\n"       // 9
        "        if i > 1 { return 3; }\n"     // 10
        "        return 1;\n"                  // 11
        "    }(x) + v(12);\n"                  // 12
        "    _ = a + b + v(13);\n"             // 13
        "}\n"};                                // 14
    const auto result = translate(source, true);
    REQUIRE_FALSE(result.has_errors());
    const auto lines = split_lines(result.cpp1);
    const auto lines_of = [&](std::string_view text) {
        auto found = std::vector<std::uint32_t>{};
        for (const auto& [generated, original] : result.source_map) {
            if (lines[generated.line - 1].find(text) != std::string_view::npos) {
                found.push_back(original.line);
            }
        }
        return found;
    };
    INFO(result.cpp1);
    for (const auto* macro : {"CPP2_ASSERT_IN_BOUNDS(", "CPP2_ASSERT_NOT_ZERO_OP("}) {
        const auto begin = result.cpp1.find(macro);
        REQUIRE(begin != std::string::npos);
        // The macro call is closed at the next `#line`.
        const auto call = std::string_view{result.cpp1}.substr(
            begin, result.cpp1.find("#line", begin) - begin);
        CHECK(std::ranges::count(call, '(') == std::ranges::count(call, ')'));
    }
    CHECK(lines_of("v(8)") == std::vector<std::uint32_t>{8});
    CHECK(lines_of("v(12)") == std::vector<std::uint32_t>{12});
    CHECK(lines_of("v(13)") == std::vector<std::uint32_t>{13});
    check_source_map("lambda in a macro argument", 14, result, translate(source, false));
}

TEST_CASE("a forward return's check of an inspect is on one line", "[source-map][hunt]") {
    // The `static_assert` copy of the returned value before it.
    const auto source = std::string{
        "g: int = 1;\n"                                                  // 1
        "r: (n: int) -> forward int = g;\n"                              // 2
        "pick: (n: int) -> forward int = inspect n -> cpp1_ref<int> {\n" // 3
        "    is 0 = r(4);\n"                                             // 4
        "    is _ = r(5);\n"                                             // 5
        "};\n"                                                           // 6
        "main: () = {\n"                                                 // 7
        "    pick(0) = r(8);\n"                                          // 8
        "}\n"};                                                          // 9
    const auto result = translate(source, true);
    REQUIRE_FALSE(result.has_errors());
    const auto lines = split_lines(result.cpp1);
    const auto lines_of = [&](std::string_view text) {
        auto found = std::vector<std::uint32_t>{};
        for (const auto& [generated, original] : result.source_map) {
            if (lines[generated.line - 1].find(text) != std::string_view::npos) {
                found.push_back(original.line);
            }
        }
        return found;
    };
    INFO(result.cpp1);
    CHECK(result.cpp1.find("static_assert(std::is_reference_v<decltype(([&]") != std::string::npos);
    CHECK(lines_of("r(4)") == std::vector<std::uint32_t>{3, 4});
    CHECK(lines_of("r(5)") == std::vector<std::uint32_t>{3, 5});
    CHECK(lines_of("r(8)") == std::vector<std::uint32_t>{8});
    check_source_map("forward return check", 9, result, translate(source, false));
}

TEST_CASE("a division's check keeps the lines after a numerator that spans lines",
          "[source-map][hunt]") {
    // The numerator's unevaluated copy is on one line; a raw string's line
    // breaks in it are followed by a `#line` back.
    const auto source = std::string{
        "v: (n: int) -> int = n;\n"            // 1
        "main: () = {\n"                       // 2
        "    x := (v(3) // comment\n"          // 3
        "        + v(4)) / v(4)\n"             // 4
        "        + v(5);\n"                    // 5
        "    y := (R\"(a\n"                    // 6
        "b)\"[0] + v(7)) / v(7)\n"             // 7
        "        + v(8);\n"                    // 8
        "    _ = x + y;\n"                     // 9
        "}\n"};                                // 10
    const auto result = translate(source, true);
    REQUIRE_FALSE(result.has_errors());
    const auto lines = split_lines(result.cpp1);
    const auto lines_of = [&](std::string_view text) {
        auto found = std::vector<std::uint32_t>{};
        for (const auto& [generated, original] : result.source_map) {
            if (lines[generated.line - 1].find(text) != std::string_view::npos) {
                found.push_back(original.line);
            }
        }
        return found;
    };
    CHECK(result.cpp1.find("CPP2_TYPEOF((v(3)") != std::string::npos);
    CHECK(lines_of("v(4)") == std::vector<std::uint32_t>{4});
    CHECK(lines_of("v(5)") == std::vector<std::uint32_t>{5});
    CHECK(lines_of("v(8)") == std::vector<std::uint32_t>{8});
    check_source_map("division numerators", 10, result, translate(source, false));
}

TEST_CASE("the copies in a list assignment and an inspect's tests and bindings are on one line",
          "[source-map][hunt]") {
    const auto source = std::string{
        "v: (n: int) -> int = n;\n"                            // 1
        "main: () = {\n"                                       // 2
        "    p: std::vector<std::pair<int, int>> = ();\n"      // 3
        "    p.push_back(:std::pair<int, int> = (1, 2));\n"   // 4
        "    p.at(\n"                                          // 5
        "        0) = (v(6),\n"                                // 6
        "        v(7));\n"                                     // 7
        "    _ = inspect p[0] -> int {\n"                      // 8
        "        is std::pair<int, decltype(1\n"               // 9
        "            + 1)>(a, b) = a + v(10);\n"               // 10
        "        is _ = v(11);\n"                              // 11
        "    };\n"                                             // 12
        "}\n"};                                                // 13
    auto options = cppfrontier::translation_options{};
    const auto result = cppfrontier::translator{}.translate({.source = source, .path = "input.cpp2"}, options);
    REQUIRE_FALSE(result.has_errors());
    const auto lines = split_lines(result.cpp1);
    const auto lines_of = [&](std::string_view text) {
        auto found = std::vector<std::uint32_t>{};
        for (const auto& [generated, original] : result.source_map) {
            if (lines[generated.line - 1].find(text) != std::string_view::npos) {
                found.push_back(original.line);
            }
        }
        return found;
    };
    CHECK(result.cpp1.find("CPP2_TYPEOF(CPP2_UFCS(at)(p)( 0)){") != std::string::npos);
    CHECK(result.cpp1.find("requires{cpp2::impl::bound_value<std::pair<int, decltype(1 + 1)>>(") !=
          std::string::npos);
    CHECK(result.cpp1.find("CPP2_TYPEOF((cpp2::impl::bound_value<std::pair<int, decltype(1 + 1)>>(") !=
          std::string::npos);
    CHECK(result.cpp1.find("if (cpp2::impl::is<std::pair<int, decltype(1 + 1)>>(") !=
          std::string::npos);
    CHECK(result.cpp1.find("auto const& [a, b] = cpp2::impl::bound_value<std::pair<int, decltype(1 + 1)>>(") !=
          std::string::npos);
    CHECK(lines_of("v(7)") == std::vector<std::uint32_t>{7});
    CHECK(lines_of("v(10)") == std::vector<std::uint32_t>{10});
    CHECK(lines_of("v(11)") == std::vector<std::uint32_t>{11});
    options.line_directives = false;
    check_source_map("one-line copies", 13, result,
                     cppfrontier::translator{}.translate_source(source, options));
}

TEST_CASE("a declaration's value on a later line is on its line", "[source-map][hunt]") {
    const auto source = std::string{
        "v: (n: int) -> int = n;\n"            // 1
        "c1: int ==\n"                         // 2
        "    v(3);\n"                          // 3
        "c2: int =\n"                          // 4
        "    v(5);\n"                          // 5
        "t: type = {\n"                        // 6
        "    c3: int ==\n"                     // 7
        "        v(8);\n"                      // 8
        "    public m: int =\n"                // 9
        "        v(10);\n"                     // 10
        "}\n"                                  // 11
        "e: @enum<i32> type = {\n"             // 12
        "    a := 1;\n"                        // 13
        "    b :=\n"                           // 14
        "        a + v(15);\n"                 // 15
        "}\n"                                  // 16
        "f: (x: int =\n"                       // 17
        "        v(18)) -> int = x;\n"         // 18
        "main: () = { }\n"};                   // 19
    const auto result = translate(source, true);
    REQUIRE_FALSE(result.has_errors());
    const auto lines = split_lines(result.cpp1);
    const auto lines_of = [&](std::string_view text) {
        auto found = std::vector<std::uint32_t>{};
        for (const auto& [generated, original] : result.source_map) {
            if (lines[generated.line - 1].find(text) != std::string_view::npos) {
                found.push_back(original.line);
            }
        }
        return found;
    };
    CHECK(lines_of("v(3)") == std::vector<std::uint32_t>{3});
    CHECK(lines_of("v(5)") == std::vector<std::uint32_t>{5});
    CHECK(lines_of("v(8)") == std::vector<std::uint32_t>{8});
    CHECK(lines_of("v(10)") == std::vector<std::uint32_t>{10});
    CHECK(lines_of("v(15)") == std::vector<std::uint32_t>{15});
    CHECK(lines_of("v(18)") == std::vector<std::uint32_t>{18});
    check_source_map("declaration values", 19, result, translate(source, false));
}

TEST_CASE("Cpp1 lines after a conditional group begin with a #line", "[source-map][hunt]") {
    // The `#line` before `#else` or `#endif` is in a group the preprocessor
    // may skip, where it counts as a line of the group.
    const auto source = std::string{
        "#if 1\n"                    // 1
        "g: () -> int = 1;\n"        // 2
        "#else\n"                    // 3
        "g: () -> int = 0;\n"        // 4
        "#endif\n"                   // 5
        "int after() { return 6; }\n" // 6
        "main: () = { }\n"};         // 7
    const auto result = translate(source, true);
    REQUIRE_FALSE(result.has_errors());
    const auto lines = split_lines(result.cpp1);
    const auto after = std::ranges::find(lines, "int after() { return 6; }");
    REQUIRE(after != lines.end());
    REQUIRE(after != lines.begin());
    CHECK(after[-1].starts_with("#line 6 "));
    check_source_map("conditional groups", 7, result, translate(source, false));
}

TEST_CASE("a fundamental conversion keeps its argument's line breaks", "[source-map][hunt]") {
    const auto source = std::string{
        "v: (n: int) -> int = n;\n" // 1
        "main: () = {\n"            // 2
        "    a := long(\n"          // 3
        "        v(4));\n"          // 4
        "    b := int(\n"           // 5
        "        v(6),\n"           // 6
        "    );\n"                  // 7
        "    _ = a + b + v(8);\n"   // 8
        "}\n"};                     // 9
    const auto result = translate(source, true);
    REQUIRE_FALSE(result.has_errors());
    const auto lines = split_lines(result.cpp1);
    const auto lines_of = [&](std::string_view text) {
        auto found = std::vector<std::uint32_t>{};
        for (const auto& [generated, original] : result.source_map) {
            if (lines[generated.line - 1].find(text) != std::string_view::npos) {
                found.push_back(original.line);
            }
        }
        return found;
    };
    INFO(result.cpp1);
    CHECK(result.cpp1.find("static_cast<long>(\n        v(4))") != std::string::npos);
    CHECK(result.cpp1.find("static_cast<int>(\n        v(6)\n    );") != std::string::npos);
    CHECK(lines_of("v(4)") == std::vector<std::uint32_t>{4});
    CHECK(lines_of("v(8)") == std::vector<std::uint32_t>{8});
    check_source_map("fundamental conversion", 9, result, translate(source, false));
}

TEST_CASE("a closer on a later line keeps its line", "[source-map][hunt]") {
    // The renderings that write a call's `)` themselves, or drop a trailing
    // comma, keep the line breaks before them.
    const auto source = std::string{
        "f: (x: int, y: int) -> int = x + y;\n" // 1
        "v: (n: int) -> int = n;\n"             // 2
        "main: () = {\n"                        // 3
        "    xs: std::vector<int> = (1, 2);\n"  // 4
        "    x := 1;\n"                         // 5
        "    a := x.f(2\n"                      // 6
        "    ) + v(7);\n"                       // 7
        "    b := f(2, 3,\n"                    // 8
        "    ) + v(9);\n"                       // 9
        "    c := xs[0,\n"                      // 10
        "    ] + v(11);\n"                      // 11
        "    d := xs[0\n"                       // 12
        "    ] + v(13);\n"                      // 13
        "    e := (x\n"                         // 14
        "    ) + v(15);\n"                      // 15
        "    _ = a + b + c + d + e;\n"          // 16
        "}\n"};                                 // 17
    const auto result = translate(source, true);
    REQUIRE_FALSE(result.has_errors());
    const auto lines = split_lines(result.cpp1);
    const auto lines_of = [&](std::string_view text) {
        auto found = std::vector<std::uint32_t>{};
        for (const auto& [generated, original] : result.source_map) {
            if (lines[generated.line - 1].find(text) != std::string_view::npos) {
                found.push_back(original.line);
            }
        }
        return found;
    };
    INFO(result.cpp1);
    for (const auto line : {7u, 9u, 11u, 13u, 15u}) {
        CHECK(lines_of("v(" + std::to_string(line) + ")") == std::vector<std::uint32_t>{line});
    }
    check_source_map("closers", 17, result, translate(source, false));
}

TEST_CASE("a contract's condition on a later line keeps its line", "[source-map][hunt]") {
    const auto source = std::string{
        "v: (n: int) -> int = n;\n"   // 1
        "main: () = {\n"              // 2
        "    a := 1;\n"               // 3
        "    assert(\n"               // 4
        "        a > v(5));\n"        // 5
        "    l := :() = {\n"          // 6
        "        assert(\n"           // 7
        "            v(8) > 0);\n"    // 8
        "    };\n"                    // 9
        "    l();\n"                  // 10
        "    _ = a + v(11);\n"        // 11
        "}\n"};                       // 12
    const auto result = translate(source, true);
    REQUIRE_FALSE(result.has_errors());
    const auto lines = split_lines(result.cpp1);
    const auto lines_of = [&](std::string_view text) {
        auto found = std::vector<std::uint32_t>{};
        for (const auto& [generated, original] : result.source_map) {
            if (lines[generated.line - 1].find(text) != std::string_view::npos) {
                found.push_back(original.line);
            }
        }
        return found;
    };
    INFO(result.cpp1);
    CHECK(lines_of("v(5)") == std::vector<std::uint32_t>{5});
    // A function expression's contract also has a copy for constant evaluation.
    CHECK(lines_of("v(8)") == std::vector<std::uint32_t>{8, 8});
    CHECK(lines_of("v(11)") == std::vector<std::uint32_t>{11});
    check_source_map("contract condition", 12, result, translate(source, false));
}

TEST_CASE("a namespace member on the namespace's line keeps its line", "[source-map][hunt]") {
    const auto source = std::string{
        "v: (n: int) -> int = n;\n"                               // 1
        "Z: namespace = { k: int == 7; f: () -> int = v(2); }\n"  // 2
        "N: namespace = { M: namespace = { j: int == 8; } }\n"    // 3
        "main: () = { _ = Z::f() + Z::k + N::M::j + v(4); }\n"}; // 4
    const auto result = translate(source, true);
    REQUIRE_FALSE(result.has_errors());
    const auto lines = split_lines(result.cpp1);
    const auto lines_of = [&](std::string_view text) {
        auto found = std::vector<std::uint32_t>{};
        for (const auto& [generated, original] : result.source_map) {
            if (lines[generated.line - 1].find(text) != std::string_view::npos) {
                found.push_back(original.line);
            }
        }
        return found;
    };
    INFO(result.cpp1);
    CHECK(lines_of("int k") == std::vector<std::uint32_t>{2});
    CHECK(lines_of("int j") == std::vector<std::uint32_t>{3});
    CHECK(lines_of("v(2)") == std::vector<std::uint32_t>{2});
    check_source_map("namespace members", 4, result, translate(source, false));
}

TEST_CASE("a type template declared at its definition is defined on its line", "[source-map][hunt]") {
    // The requires clause names `Other`, so `Sized` is declared just before
    // its definition, not with the other types.
    const auto source = std::string{
        "v: (n: int) -> int = n;\n"                                                          // 1
        "Other: type = { o: int = 0; }\n"                                                    // 2
        "Sized: <T> type requires (sizeof(T) == sizeof(Other)) = { public t: T = v(3); }\n" // 3
        "main: () = { s: Sized<int> = (); _ = s.t + v(4); }\n"};                             // 4
    const auto result = translate(source, true);
    REQUIRE_FALSE(result.has_errors());
    const auto lines = split_lines(result.cpp1);
    const auto lines_of = [&](std::string_view text) {
        auto found = std::vector<std::uint32_t>{};
        for (const auto& [generated, original] : result.source_map) {
            if (lines[generated.line - 1].find(text) != std::string_view::npos) {
                found.push_back(original.line);
            }
        }
        return found;
    };
    INFO(result.cpp1);
    CHECK(lines_of("struct Sized;") == std::vector<std::uint32_t>{3});
    CHECK(lines_of("v(3)") == std::vector<std::uint32_t>{3});
    check_source_map("declared at definition", 4, result, translate(source, false));
}

TEST_CASE("a namespace member written after a later one keeps its line", "[source-map][hunt]") {
    // `T` names `j`, so `j` is defined first.
    const auto source = std::string{
        "v: (n: int) -> int == n;\n"                          // 1
        "M: namespace = {\n"                                  // 2
        "    T: type = { public x: int = j * v(3); }\n"       // 3
        "    j: int == 4;\n"                                  // 4
        "}\n"                                                 // 5
        "main: () = { t: M::T = (); _ = t.x + v(6); }\n"};   // 6
    const auto result = translate(source, true);
    REQUIRE_FALSE(result.has_errors());
    const auto lines = split_lines(result.cpp1);
    const auto lines_of = [&](std::string_view text) {
        auto found = std::vector<std::uint32_t>{};
        for (const auto& [generated, original] : result.source_map) {
            if (lines[generated.line - 1].find(text) != std::string_view::npos) {
                found.push_back(original.line);
            }
        }
        return found;
    };
    INFO(result.cpp1);
    REQUIRE(result.cpp1.find("int j") < result.cpp1.find("v(3)"));
    CHECK(lines_of("int j") == std::vector<std::uint32_t>{4});
    CHECK(lines_of("v(3)") == std::vector<std::uint32_t>{3});
    check_source_map("namespace member order", 6, result, translate(source, false));
}

TEST_CASE("a member written after a member of a later line keeps its line", "[source-map][hunt]") {
    // `total` names `w` and `inner::j`, so they are defined before it, and
    // `inner` after `w`.
    const auto source = std::string{
        "v: (n: int) -> int == n;\n"                              // 1
        "outer: type = {\n"                                       // 2
        "    public total: int == inner::j + w;\n"                // 3
        "    inner: type = { public j: int == v(4); }\n"          // 4
        "    public w: int == v(5);\n"                            // 5
        "}\n"                                                     // 6
        "main: () = { _ = outer::total + v(7); }\n"};            // 7
    const auto result = translate(source, true);
    REQUIRE_FALSE(result.has_errors());
    const auto lines = split_lines(result.cpp1);
    const auto lines_of = [&](std::string_view text) {
        auto found = std::vector<std::uint32_t>{};
        for (const auto& [generated, original] : result.source_map) {
            if (lines[generated.line - 1].find(text) != std::string_view::npos) {
                found.push_back(original.line);
            }
        }
        return found;
    };
    INFO(result.cpp1);
    CHECK(lines_of("v(4)") == std::vector<std::uint32_t>{4});
    CHECK(lines_of("v(5)") == std::vector<std::uint32_t>{5});
    CHECK(lines_of("int total") == std::vector<std::uint32_t>{3});
    check_source_map("member order", 7, result, translate(source, false));
}

TEST_CASE("a function contract's condition on a later line keeps its line", "[source-map][hunt]") {
    const auto source = std::string{
        "v: (n: int) -> int = n;\n"        // 1
        "f: (a: int) -> (r: int)\n"        // 2
        "    pre(\n"                       // 3
        "        a > v(4))\n"              // 4
        "    post(\n"                      // 5
        "        r > v(6))\n"              // 6
        "    = { r = a + v(7); }\n"        // 7
        "main: () = { _ = f(1) + v(8); }\n"}; // 8
    const auto result = translate(source, true);
    REQUIRE_FALSE(result.has_errors());
    const auto lines = split_lines(result.cpp1);
    const auto lines_of = [&](std::string_view text) {
        auto found = std::vector<std::uint32_t>{};
        for (const auto& [generated, original] : result.source_map) {
            if (lines[generated.line - 1].find(text) != std::string_view::npos) {
                found.push_back(original.line);
            }
        }
        return found;
    };
    INFO(result.cpp1);
    CHECK(lines_of("v(4)") == std::vector<std::uint32_t>{4});
    CHECK(lines_of("v(6)") == std::vector<std::uint32_t>{6});
    CHECK(lines_of("v(7)") == std::vector<std::uint32_t>{7});
    check_source_map("function contract condition", 8, result, translate(source, false));
}

TEST_CASE("a member's declared initializer copied into a constructor or assignment keeps its line",
          "[source-map][hunt]") {
    const auto source = std::string{
        "v: (n: int) -> int = n;\n"                             // 1
        "B: @copyable type = {\n"                               // 2
        "    public k: int = 0;\n"                              // 3
        "    operator=: (out this, x: int) = { k = x; }\n"      // 4
        "}\n"                                                   // 5
        "S: @struct type = {\n"                                 // 6
        "    this: B = (v(7));\n"                               // 7
        "    a: int;\n"                                         // 8
        "}\n"                                                   // 9
        "U: type = {\n"                                         // 10
        "    this: B = (v(11));\n"                              // 11
        "    m: int = 1;\n"                                     // 12
        "    operator=: (out this, x: int) = {\n"               // 13
        "        m = v(14) + x;\n"                              // 14
        "    }\n"                                               // 15
        "}\n"                                                   // 16
        "V: @value type = {\n"                                  // 17
        "    this: B = (v(18));\n"                              // 18
        "}\n"                                                   // 19
        "X: type = {\n"                                         // 20
        "    this: B = (v(21));\n"                              // 21
        "    m: int = v(22);\n"                                 // 22
        "    operator=: (out this) = { }\n"                     // 23
        "    operator=: (inout this, x: int) = { }\n"           // 24
        "}\n"                                                   // 25
        "main: () = { s: S = (1); u: U = (2); w: V = (); y: X = (); y = 5; }\n"}; // 26
    const auto result = translate(source, true);
    REQUIRE_FALSE(result.has_errors());
    const auto lines = split_lines(result.cpp1);
    const auto lines_of = [&](std::string_view text) {
        auto found = std::vector<std::uint32_t>{};
        for (const auto& [generated, original] : result.source_map) {
            if (lines[generated.line - 1].find(text) != std::string_view::npos) {
                found.push_back(original.line);
            }
        }
        return found;
    };
    INFO(result.cpp1);
    CHECK(lines_of("B{v(7)}") == std::vector<std::uint32_t>{7});
    CHECK(lines_of("a{CPP2_FORWARD(a_)}") == std::vector<std::uint32_t>{6});
    CHECK(lines_of("B{v(11)}") == std::vector<std::uint32_t>{11});
    CHECK(lines_of("m{v(14) + x}") == std::vector<std::uint32_t>{14});
    CHECK(lines_of("B{v(18)}") == std::vector<std::uint32_t>{18});
    CHECK(lines_of("v(21)") == std::vector<std::uint32_t>{21, 21});
    CHECK(lines_of("m = v(22)") == std::vector<std::uint32_t>{22});
    check_source_map("copied initializers", 26, result, translate(source, false));
}

TEST_CASE("a copied requires clause, base or helper default keeps its line", "[source-map][hunt]") {
    const auto source = std::string{
        "f: <T> (x: T) -> int\n"                                // 1
        "    requires (sizeof(T) > 2)\n"                        // 2
        "= { return x; }\n"                                     // 3
        "R: <T> type\n"                                         // 4
        "    requires (sizeof(T) > 5)\n"                        // 5
        "= {\n"                                                 // 6
        "    m: int;\n"                                         // 7
        "    operator=: (out this, n: int) = {\n"               // 8
        "        m = n;\n"                                      // 9
        "    }\n"                                               // 10
        "    g: (this) -> int = m + 11;\n"                      // 11
        "}\n"                                                   // 12
        "B: <T> type = { }\n"                                   // 13
        "D: type = {\n"                                         // 14
        "    this: B<int[15]> = ();\n"                          // 15
        "    this: B<long[16]> = ();\n"                         // 16
        "}\n"                                                   // 17
        "H: @cpp1_rule_of_zero type = {\n"                      // 18
        "    public a: int = 19;\n"                             // 19
        "    this: B<int> = ();\n"                              // 20
        "}\n"                                                   // 21
        "main: () = { d: D = (); h: H = (); r: R<long> = (1); _ = f(1) + r.g(); }\n"}; // 22
    const auto result = translate(source, true);
    REQUIRE_FALSE(result.has_errors());
    const auto lines = split_lines(result.cpp1);
    const auto lines_of = [&](std::string_view text) {
        auto found = std::vector<std::uint32_t>{};
        for (const auto& [generated, original] : result.source_map) {
            // A type's data list, on its closing line, repeats its bases.
            const auto& line = lines[generated.line - 1];
            if (line.find(text) != std::string_view::npos &&
                line.find("__cpp2_data") == std::string_view::npos) {
                found.push_back(original.line);
            }
        }
        return found;
    };
    INFO(result.cpp1);
    // The forward declarations' and the definitions' copies, the type's
    // out-of-line members' included, are mapped.
    CHECK(lines_of("sizeof(T),2") == std::vector<std::uint32_t>{2, 2});
    CHECK(lines_of("sizeof(T),5") == std::vector<std::uint32_t>{5, 5, 5, 5, 5});
    CHECK(lines_of("R<T>::R(") == std::vector<std::uint32_t>{8});
    CHECK(lines_of("R<T>::g()") == std::vector<std::uint32_t>{11});
    CHECK(lines_of("int[15]") == std::vector<std::uint32_t>{15});
    CHECK(lines_of("long[16]") == std::vector<std::uint32_t>{16});
    CHECK(lines_of("{19}") == std::vector<std::uint32_t>{19});
    // A constructor's head that its member initializers follow on a later
    // line ends without a space.
    for (const auto line : lines) CHECK_FALSE(line.ends_with(") "));
    check_source_map("copied lines", 22, result, translate(source, false));
}

TEST_CASE("a copied requires clause on several lines adds no lines to the text around it",
          "[source-map][hunt]") {
    const auto source = std::string{
        "f: <T> (x: T) -> int\n"                                // 1
        "    requires std::is_integral_v<T> &&\n"               // 2
        "        (sizeof(T) > 2)\n"                             // 3
        "= {\n"                                                 // 4
        "    return x + 5;\n"                                   // 5
        "}\n"                                                   // 6
        "R: <T> type\n"                                         // 7
        "    requires std::is_integral_v<T> &&\n"               // 8
        "        (sizeof(T) > 1)\n"                             // 9
        "= {\n"                                                 // 10
        "    public m: T = 11;\n"                               // 11
        "    g: (this) -> T = {\n"                              // 12
        "        return m + 13;\n"                              // 13
        "    }\n"                                               // 14
        "}\n"                                                   // 15
        "main: () = { r: R<long> = (); _ = f(1) + r.g(); }\n"}; // 16
    const auto result = translate(source, true);
    REQUIRE_FALSE(result.has_errors());
    const auto lines = split_lines(result.cpp1);
    const auto lines_of = [&](std::string_view text) {
        auto found = std::vector<std::uint32_t>{};
        for (const auto& [generated, original] : result.source_map) {
            if (lines[generated.line - 1].find(text) != std::string_view::npos) {
                found.push_back(original.line);
            }
        }
        return found;
    };
    INFO(result.cpp1);
    CHECK(lines_of("x + 5") == std::vector<std::uint32_t>{5});
    CHECK(lines_of("{11}") == std::vector<std::uint32_t>{11});
    CHECK(lines_of("m + 13") == std::vector<std::uint32_t>{13});
    check_source_map("copied lines", 16, result, translate(source, false));
}

TEST_CASE("an is, as, range or typed value written across lines keeps the lines after it", "[source-map][hunt]") {
    const auto source = std::string{
        "main: () = {\n"                                        // 1
        "    x := 1;\n"                                         // 2
        "    a := (x\n"                                         // 3
        "        as long)\n"                                    // 4
        "        + 5;\n"                                        // 5
        "    b := (x\n"                                         // 6
        "        is int) + 7;\n"                                // 7
        "    c := (x\n"                                         // 8
        "        is (1)) + 9;\n"                                // 9
        "    _ = a + b + c;\n"                                  // 10
        "    d := (0\n"                                         // 11
        "        ..< 3).ssize() + 12;\n"                        // 12
        "    e := (:i64 =\n"                                    // 13
        "        5) + 14;\n"                                    // 14
        "    _ = d + e;\n"                                      // 15
        "}\n"};                                                 // 16
    const auto result = translate(source, true);
    REQUIRE_FALSE(result.has_errors());
    const auto lines = split_lines(result.cpp1);
    const auto lines_of = [&](std::string_view text) {
        auto found = std::vector<std::uint32_t>{};
        for (const auto& [generated, original] : result.source_map) {
            if (lines[generated.line - 1].find(text) != std::string_view::npos) {
                found.push_back(original.line);
            }
        }
        return found;
    };
    INFO(result.cpp1);
    CHECK(lines_of("+ 5") == std::vector<std::uint32_t>{5});
    CHECK(lines_of("+ 7") == std::vector<std::uint32_t>{7});
    CHECK(lines_of("+ 9") == std::vector<std::uint32_t>{9});
    CHECK(lines_of("move(a) + ") == std::vector<std::uint32_t>{10});
    CHECK(lines_of("+ 12") == std::vector<std::uint32_t>{12});
    CHECK(lines_of("+ 14") == std::vector<std::uint32_t>{14});
    check_source_map("is, as, a range and a typed value", 16, result, translate(source, false));
}
