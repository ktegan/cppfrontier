#include <catch2/catch_all.hpp>
#include <cppfrontier/translator.hpp>
#include "test_support.hpp"

#include <algorithm>
#include <array>
#include <filesystem>
#include <string>
#include <type_traits>
#include <utility>
#include <vector>

namespace {

struct runtime_case final {
    const char* name;
    std::filesystem::path source_path;
    std::string expected_output;
    int exit_status = 0;
};

}

// Sharded so that `ctest -j` runs the programs in parallel.
TEMPLATE_TEST_CASE("curated upstream programs translate and run", "[runtime][upstream]",
                   (std::integral_constant<int, 0>), (std::integral_constant<int, 1>)) {
    constexpr auto shard_count = 2;
    const auto test_directory = std::filesystem::path{CPPFRONTIER_UPSTREAM_DIR} / "regression-tests";
    const auto cases = std::vector<runtime_case>{
        {"pure2-hello.cpp2", test_directory / "pure2-hello.cpp2", "Hello [world]\n"},
        {"pure2-synthesize-rightshift-and-rightshifteq.cpp2",
            test_directory / "pure2-synthesize-rightshift-and-rightshifteq.cpp2", "4\n"},
        {"pure2-function-multiple-forward-arguments.cpp2",
            test_directory / "pure2-function-multiple-forward-arguments.cpp2", "abc\n"},
        {"pure2-bounds-safety-span.cpp2", test_directory / "pure2-bounds-safety-span.cpp2",
            ">> decorated\n>> hello\n>> world\n"},
        {"pure2-intro-example-three-loops.cpp2",
            test_directory / "pure2-intro-example-three-loops.cpp2",
            ">> hello\n>> big\n>> world\n  **  **  **\n"
            ">> [hello]\n>> [big]\n>> [world]\n>> end of program\n"},
        {"pure2-break-continue.cpp2", test_directory / "pure2-break-continue.cpp2",
            "while_continue_inner:\n  00 inner 01 02 inner outer "
            "10 inner 11 12 inner outer 20 inner 21 22 inner outer \n"
            "while_continue_outer:\n  00 inner 01 10 inner 11 20 inner 21 \n"
            "while_break_inner:\n  00 inner 01 outer 10 inner 11 outer "
            "20 inner 21 outer \n"
            "while_break_outer:\n  00 inner 01 \n"
            "\ndo_continue_inner:\n  00 inner 01 02 inner outer "
            "10 inner 11 12 inner outer 20 inner 21 22 inner outer \n"
            "do_continue_outer:\n  00 inner 01 10 inner 11 20 inner 21 \n"
            "do_break_inner:\n  00 inner 01 outer 10 inner 11 outer "
            "20 inner 21 outer \n"
            "do_break_outer:\n  00 inner 01 \n"
            "\nfor_continue_inner:\n  00 inner 01 02 inner outer "
            "10 inner 11 12 inner outer 20 inner 21 22 inner outer \n"
            "for_continue_outer:\n  00 inner 01 10 inner 11 20 inner 21 \n"
            "for_break_inner:\n  00 inner 01 outer 10 inner 11 outer "
            "20 inner 21 outer \n"
            "for_break_outer:\n  00 inner 01 "},
        {"mixed-hello.cpp2", test_directory / "mixed-hello.cpp2", "Hello [world]\n"},
        {"mixed-intro-for-with-counter-include-last.cpp2",
            test_directory / "mixed-intro-for-with-counter-include-last.cpp2",
            "1 42\n2 84\n3 168\n4 336\n5 672\n"},
    };

    auto index = 0;
    for (const auto& runtime_case : cases) {
        if (index++ % shard_count != TestType::value) continue;
        CAPTURE(runtime_case.name);
        auto source = test_support::read_file(runtime_case.source_path);
        if (source.find("#define CPP2_INCLUDE_STD Yes") == std::string::npos) {
            source.insert(0, "#define CPP2_INCLUDE_STD Yes\n#include \"cpp2util.h\"\n");
        }
        const auto translation = cppfrontier::translator{}.translate_source(source);

        REQUIRE_FALSE(translation.cpp1.empty());
        CHECK(std::none_of(translation.diagnostics.begin(), translation.diagnostics.end(),
            [](const auto& issue) { return issue.severity == cppfrontier::diagnostic_severity::error; }));

        const auto compiler = std::string{CPPFRONTIER_GXX};
        if (compiler.empty()) {
            SKIP("g++ is unavailable");
        }

        const auto scratch = test_support::scratch_dir("cppfrontier-runtime");
        const auto cpp1_path = scratch / (std::filesystem::path{runtime_case.name}.stem().string() + ".cpp");
        const auto executable_path = scratch / std::filesystem::path{runtime_case.name}.stem();
        test_support::write_file(cpp1_path, translation.cpp1);

        const auto compiler_result = test_support::run_process({compiler, "-std=c++23", "-I",
            CPPFRONTIER_RUNTIME_INCLUDE, "-o", executable_path.string(), cpp1_path.string()}, scratch,
            std::chrono::seconds{60});
        INFO("compiler output: " << compiler_result.output);
        REQUIRE_FALSE(compiler_result.timed_out);
        REQUIRE(compiler_result.exit_status == 0);

        const auto run_result = test_support::run_process(
            {executable_path.string()}, scratch, std::chrono::seconds{10});
        INFO("program output: " << run_result.output);
        INFO("program output size: " << run_result.output.size());
        INFO("expected output size: " << runtime_case.expected_output.size());
        REQUIRE_FALSE(run_result.timed_out);
        CHECK(run_result.exit_status == runtime_case.exit_status);
        CHECK(std::equal(runtime_case.expected_output.begin(), runtime_case.expected_output.end(),
            run_result.output.begin(), run_result.output.end()));
    }
}

TEST_CASE("expression bodies and copy parameters compile and run", "[runtime][expression-body]") {
    const auto source = std::string{
        "#include <iostream>\n"
        "#include <string>\n"
        "sum: (a: int, b: int) = a + b;\n"
        "copy_text: (copy text: std::string) -> std::string = text;\n"
        "main: () -> int = {\n"
        "    std::cout << copy_text(\"hello\") << ' ' << sum(40, 2) << '\\n';\n"
        "    return 0;\n"
        "}\n"};
    const auto translation = cppfrontier::translator{}.translate_source(source);
    INFO(translation.cpp1);
    REQUIRE_FALSE(translation.has_errors());

    const auto compiler = std::string{CPPFRONTIER_GXX};
    if (compiler.empty()) SKIP("g++ is unavailable");

    const auto scratch = test_support::scratch_dir("cppfrontier-expression-body");
    const auto cpp1_path = scratch / "expression-body.cpp";
    const auto executable_path = scratch / "expression-body";
    test_support::write_file(cpp1_path, translation.cpp1);

    const auto compiler_result = test_support::run_process({compiler, "-std=c++23", "-I",
        CPPFRONTIER_RUNTIME_INCLUDE, "-o", executable_path.string(), cpp1_path.string()}, scratch,
        std::chrono::seconds{60});
    INFO("compiler output: " << compiler_result.output);
    REQUIRE_FALSE(compiler_result.timed_out);
    REQUIRE(compiler_result.exit_status == 0);

    const auto run_result = test_support::run_process(
        {executable_path.string()}, scratch, std::chrono::seconds{10});
    INFO("program output: " << run_result.output);
    REQUIRE_FALSE(run_result.timed_out);
    CHECK(run_result.exit_status == 0);
    CHECK(run_result.output == "hello 42\n");
}

TEST_CASE("template aliases compile and run", "[runtime][aliases][templates]") {
    const auto source = std::string{
        "#include <vector>\n"
        "box: <T> type == std::vector<T>;\n"
        "main: () -> int = {\n"
        "    cards: box<int> = (1, 2, 3);\n"
        "    return cpp2::unchecked_narrow<int>(cards.size()) - 3;\n"
        "}\n"};
    const auto translation = cppfrontier::translator{}.translate_source(source);
    INFO(translation.cpp1);
    REQUIRE_FALSE(translation.has_errors());
    CHECK(translation.cpp1.find("template<typename T> using box = std::vector<T>;") !=
          std::string::npos);

    const auto compiler = std::string{CPPFRONTIER_GXX};
    if (compiler.empty()) SKIP("g++ is unavailable");

    const auto scratch = test_support::scratch_dir("cppfrontier-local-alias");
    const auto cpp1_path = scratch / "local-alias.cpp";
    const auto executable_path = scratch / "local-alias";
    test_support::write_file(cpp1_path, translation.cpp1);

    const auto compiler_result = test_support::run_process({compiler, "-std=c++23", "-I",
        CPPFRONTIER_RUNTIME_INCLUDE, "-o", executable_path.string(), cpp1_path.string()}, scratch,
        std::chrono::seconds{60});
    INFO("compiler output: " << compiler_result.output);
    REQUIRE_FALSE(compiler_result.timed_out);
    REQUIRE(compiler_result.exit_status == 0);

    const auto run_result = test_support::run_process(
        {executable_path.string()}, scratch, std::chrono::seconds{10});
    INFO("program output: " << run_result.output);
    REQUIRE_FALSE(run_result.timed_out);
    CHECK(run_result.exit_status == 0);
}

TEST_CASE("string interpolation compiles and preserves literal text",
          "[runtime][interpolation]") {
    const auto source = std::string{
        "#include <iostream>\n"
        "main: () -> int = {\n"
        "    x := 5;\n"
        "    std::cout << \"a (x)$ b; (x)$(x)$; (x:04d)$; (x:)$; $5; \\\"(x)$\\\"\\n\";\n"
        "}\n"};
    const auto translation = cppfrontier::translator{}.translate_source(source);
    INFO(translation.cpp1);
    REQUIRE_FALSE(translation.has_errors());

    const auto compiler = std::string{CPPFRONTIER_GXX};
    if (compiler.empty()) SKIP("g++ is unavailable");

    const auto scratch = test_support::scratch_dir("cppfrontier-interpolation");
    const auto cpp1_path = scratch / "interpolation.cpp";
    const auto executable_path = scratch / "interpolation";
    test_support::write_file(cpp1_path, translation.cpp1);

    const auto compiler_result = test_support::run_process({compiler, "-std=c++23", "-I",
        CPPFRONTIER_RUNTIME_INCLUDE, "-o", executable_path.string(), cpp1_path.string()},
        scratch, std::chrono::seconds{60});
    INFO("compiler output: " << compiler_result.output);
    REQUIRE_FALSE(compiler_result.timed_out);
    REQUIRE(compiler_result.exit_status == 0);

    const auto run_result = test_support::run_process(
        {executable_path.string()}, scratch, std::chrono::seconds{10});
    INFO("program output: " << run_result.output);
    REQUIRE_FALSE(run_result.timed_out);
    CHECK(run_result.exit_status == 0);
    CHECK(run_result.output == "a 5 b; 55; 0005; 5; $5; \"5\"\n");
}

TEST_CASE("move this operator= compiles and runs as a destructor",
          "[runtime][types][destructor]") {
    const auto source = std::string{
        "#include <iostream>\n"
        "Widget: type = {\n"
        "    operator=: (move this) = { std::cout << \"destroyed\\n\"; }\n"
        "}\n"
        "main: () -> int = {\n"
        "    widget: Widget = ( );\n"
        "}\n"};
    const auto translation = cppfrontier::translator{}.translate_source(source);
    INFO(translation.cpp1);
    REQUIRE_FALSE(translation.has_errors());

    const auto compiler = std::string{CPPFRONTIER_GXX};
    if (compiler.empty()) SKIP("g++ is unavailable");

    const auto scratch = test_support::scratch_dir("cppfrontier-destructor");
    const auto cpp1_path = scratch / "destructor.cpp";
    const auto executable_path = scratch / "destructor";
    test_support::write_file(cpp1_path, translation.cpp1);

    const auto compiler_result = test_support::run_process({compiler, "-std=c++23", "-I",
        CPPFRONTIER_RUNTIME_INCLUDE, "-o", executable_path.string(), cpp1_path.string()},
        scratch, std::chrono::seconds{60});
    INFO("compiler output: " << compiler_result.output);
    REQUIRE_FALSE(compiler_result.timed_out);
    REQUIRE(compiler_result.exit_status == 0);

    const auto run_result = test_support::run_process(
        {executable_path.string()}, scratch, std::chrono::seconds{10});
    INFO("program output: " << run_result.output);
    REQUIRE_FALSE(run_result.timed_out);
    CHECK(run_result.exit_status == 0);
    CHECK(run_result.output == "destroyed\n");
}

TEST_CASE("explicit this member access compiles and runs", "[runtime][types][this]") {
    const auto source = std::string{
        "#include <iostream>\n"
        "Widget: type = {\n"
        "    value: int = 0;\n"
        "    set: (inout this, next: int) = { this.value = next; }\n"
        "    get: (this) -> int = this.value;\n"
        "}\n"
        "main: () -> int = {\n"
        "    widget: Widget = ( );\n"
        "    widget.set(42);\n"
        "    std::cout << widget.get() << '\\n';\n"
        "}\n"};
    const auto translation = cppfrontier::translator{}.translate_source(source);
    INFO(translation.cpp1);
    REQUIRE_FALSE(translation.has_errors());
    CHECK(translation.cpp1.find("(*this).value") != std::string::npos);

    const auto compiler = std::string{CPPFRONTIER_GXX};
    if (compiler.empty()) SKIP("g++ is unavailable");

    const auto scratch = test_support::scratch_dir("cppfrontier-this");
    const auto cpp1_path = scratch / "this.cpp";
    const auto executable_path = scratch / "this";
    test_support::write_file(cpp1_path, translation.cpp1);

    const auto compiler_result = test_support::run_process({compiler, "-std=c++23", "-I",
        CPPFRONTIER_RUNTIME_INCLUDE, "-o", executable_path.string(), cpp1_path.string()},
        scratch, std::chrono::seconds{60});
    INFO("compiler output: " << compiler_result.output);
    REQUIRE_FALSE(compiler_result.timed_out);
    REQUIRE(compiler_result.exit_status == 0);

    const auto run_result = test_support::run_process(
        {executable_path.string()}, scratch, std::chrono::seconds{10});
    INFO("program output: " << run_result.output);
    REQUIRE_FALSE(run_result.timed_out);
    CHECK(run_result.exit_status == 0);
    CHECK(run_result.output == "42\n");
}

TEST_CASE("range expressions compile and run with negative bounds", "[runtime][loops][range]") {
    const auto source = std::string{
        "#include <iostream>\n"
        "main: () -> int = {\n"
        "    for -2 ..< 2 do (value) { std::cout << value; }\n"
        "    std::cout << '\\n';\n"
        "    for 1 ..= 3 do (value) { std::cout << value; }\n"
        "    std::cout << '\\n';\n"
        "}\n"};
    const auto translation = cppfrontier::translator{}.translate_source(source);
    INFO(translation.cpp1);
    REQUIRE_FALSE(translation.has_errors());
    CHECK(translation.cpp1.find("cpp2::range(-2,2)") != std::string::npos);
    CHECK(translation.cpp1.find("cpp2::range(1,3,true)") != std::string::npos);

    const auto compiler = std::string{CPPFRONTIER_GXX};
    if (compiler.empty()) SKIP("g++ is unavailable");

    const auto scratch = test_support::scratch_dir("cppfrontier-range-expressions");
    const auto cpp1_path = scratch / "range-expressions.cpp";
    const auto executable_path = scratch / "range-expressions";
    test_support::write_file(cpp1_path, translation.cpp1);

    const auto compiler_result = test_support::run_process({compiler, "-std=c++23", "-I",
        CPPFRONTIER_RUNTIME_INCLUDE, "-o", executable_path.string(), cpp1_path.string()},
        scratch, std::chrono::seconds{60});
    INFO("compiler output: " << compiler_result.output);
    REQUIRE_FALSE(compiler_result.timed_out);
    REQUIRE(compiler_result.exit_status == 0);

    const auto run_result = test_support::run_process(
        {executable_path.string()}, scratch, std::chrono::seconds{10});
    INFO("program output: " << run_result.output);
    REQUIRE_FALSE(run_result.timed_out);
    CHECK(run_result.exit_status == 0);
    CHECK(run_result.output == "-2-101\n123\n");
}

TEST_CASE("typed out parameters compile and run", "[runtime][parameters][out]") {
    const auto source = std::string{
        "#include <iostream>\n"
        "fill: (out value: int) = { value = 42; }\n"
        "main: () -> int = {\n"
        "    value: int = 0;\n"
        "    fill(out value);\n"
        "    std::cout << value << '\\n';\n"
        "}\n"};
    const auto translation = cppfrontier::translator{}.translate_source(source);
    INFO(translation.cpp1);
    REQUIRE_FALSE(translation.has_errors());
    CHECK(translation.cpp1.find("cpp2::impl::out<int> value") != std::string::npos);
    CHECK(translation.cpp1.find("value.construct(std::type_identity_t<int>{42})") !=
          std::string::npos);
    CHECK(translation.cpp1.find("cpp2::impl::out(&value)") != std::string::npos);

    const auto compiler = std::string{CPPFRONTIER_GXX};
    if (compiler.empty()) SKIP("g++ is unavailable");

    const auto scratch = test_support::scratch_dir("cppfrontier-out");
    const auto cpp1_path = scratch / "out.cpp";
    const auto executable_path = scratch / "out";
    test_support::write_file(cpp1_path, translation.cpp1);

    const auto compiler_result = test_support::run_process({compiler, "-std=c++23", "-I",
        CPPFRONTIER_RUNTIME_INCLUDE, "-o", executable_path.string(), cpp1_path.string()},
        scratch, std::chrono::seconds{60});
    INFO("compiler output: " << compiler_result.output);
    REQUIRE_FALSE(compiler_result.timed_out);
    REQUIRE(compiler_result.exit_status == 0);

    const auto run_result = test_support::run_process(
        {executable_path.string()}, scratch, std::chrono::seconds{10});
    INFO("program output: " << run_result.output);
    REQUIRE_FALSE(run_result.timed_out);
    CHECK(run_result.exit_status == 0);
    CHECK(run_result.output == "42\n");
}

TEST_CASE("deferred local initialization narrows literal assignments",
          "[runtime][initializers][deferred]") {
    const auto source = std::string{
        "#include <iostream>\n"
        "main: () -> int = {\n"
        "    small: u8;\n"
        "    small = 'a';\n"
        "    medium: i16;\n"
        "    medium = 3;\n"
        "    std::cout << (small as int) << ':' << medium << '\\n';\n"
        "}\n"};
    const auto translation = cppfrontier::translator{}.translate_source(source);
    INFO(translation.cpp1);
    REQUIRE_FALSE(translation.has_errors());
    CHECK(translation.cpp1.find("cpp2::impl::deferred_init<unsigned char> small") !=
          std::string::npos);
    CHECK(translation.cpp1.find("small.construct(std::type_identity_t<unsigned char>{'a'})") !=
          std::string::npos);
    CHECK(translation.cpp1.find("medium.construct(std::type_identity_t<short>{3})") !=
          std::string::npos);

    const auto compiler = std::string{CPPFRONTIER_GXX};
    if (compiler.empty()) SKIP("g++ is unavailable");

    const auto scratch = test_support::scratch_dir("cppfrontier-deferred");
    const auto cpp1_path = scratch / "deferred.cpp";
    const auto executable_path = scratch / "deferred";
    test_support::write_file(cpp1_path, translation.cpp1);

    const auto compiler_result = test_support::run_process({compiler, "-std=c++23", "-I",
        CPPFRONTIER_RUNTIME_INCLUDE, "-o", executable_path.string(), cpp1_path.string()},
        scratch, std::chrono::seconds{60});
    INFO("compiler output: " << compiler_result.output);
    REQUIRE_FALSE(compiler_result.timed_out);
    REQUIRE(compiler_result.exit_status == 0);

    const auto run_result = test_support::run_process(
        {executable_path.string()}, scratch, std::chrono::seconds{10});
    INFO("program output: " << run_result.output);
    REQUIRE_FALSE(run_result.timed_out);
    CHECK(run_result.exit_status == 0);
    CHECK(run_result.output == "97:3\n");
}

TEST_CASE("try and catch handlers compile and run", "[runtime][exceptions]") {
    const auto source = std::string{
        "#include <iostream>\n"
        "#include <stdexcept>\n"
        "main: () -> int = {\n"
        "    try {\n"
        "        throw(42);\n"
        "    } catch (i: int) {\n"
        "        std::cout << \"int \" << i << '\\n';\n"
        "    } catch (_) {\n"
        "        std::cout << \"other\\n\";\n"
        "    }\n"
        "    try {\n"
        "        throw(std::runtime_error(\"boom\"));\n"
        "    } catch (error: std::runtime_error) {\n"
        "        std::cout << error.what() << '\\n';\n"
        "    }\n"
        "    try {\n"
        "        throw(1.5);\n"
        "    } catch (_) {\n"
        "        std::cout << \"other\\n\";\n"
        "    }\n"
        "    return 0;\n"
        "}\n"};
    const auto translation = cppfrontier::translator{}.translate_source(source);
    INFO(translation.cpp1);
    REQUIRE_FALSE(translation.has_errors());

    const auto compiler = std::string{CPPFRONTIER_GXX};
    if (compiler.empty()) SKIP("g++ is unavailable");

    const auto scratch = test_support::scratch_dir("cppfrontier-exceptions");
    const auto cpp1_path = scratch / "exceptions.cpp";
    const auto executable_path = scratch / "exceptions";
    test_support::write_file(cpp1_path, translation.cpp1);

    const auto compiler_result = test_support::run_process({compiler, "-std=c++23", "-I",
        CPPFRONTIER_RUNTIME_INCLUDE, "-o", executable_path.string(), cpp1_path.string()}, scratch,
        std::chrono::seconds{60});
    INFO("compiler output: " << compiler_result.output);
    REQUIRE_FALSE(compiler_result.timed_out);
    REQUIRE(compiler_result.exit_status == 0);

    const auto run_result = test_support::run_process(
        {executable_path.string()}, scratch, std::chrono::seconds{10});
    INFO("program output: " << run_result.output);
    REQUIRE_FALSE(run_result.timed_out);
    CHECK(run_result.exit_status == 0);
    CHECK(run_result.output == "int 42\nboom\nother\n");
}

TEST_CASE("function-local statics persist across calls", "[runtime][locals][static]") {
    const auto source = std::string{
        "#include <iostream>\n"
        "next_value: () -> int = {\n"
        "    static counter: int = 0;\n"
        "    static deduced := 0;\n"
        "    ordinary := 0;\n"
        "    counter += 1;\n"
        "    deduced += 1;\n"
        "    ordinary += 1;\n"
        "    return counter * 100 + deduced * 10 + ordinary;\n"
        "}\n"
        "main: () -> int = {\n"
        "    first := next_value();\n"
        "    second := next_value();\n"
        "    std::cout << first << ' ' << second << '\\n';\n"
        "    return 0;\n"
        "}\n"};
    const auto translation = cppfrontier::translator{}.translate_source(source);
    INFO(translation.cpp1);
    REQUIRE_FALSE(translation.has_errors());

    const auto compiler = std::string{CPPFRONTIER_GXX};
    if (compiler.empty()) SKIP("g++ is unavailable");

    const auto scratch = test_support::scratch_dir("cppfrontier-local-static");
    const auto cpp1_path = scratch / "local-static.cpp";
    const auto executable_path = scratch / "local-static";
    test_support::write_file(cpp1_path, translation.cpp1);

    const auto compiler_result = test_support::run_process({compiler, "-std=c++23", "-I",
        CPPFRONTIER_RUNTIME_INCLUDE, "-o", executable_path.string(), cpp1_path.string()}, scratch,
        std::chrono::seconds{60});
    INFO("compiler output: " << compiler_result.output);
    REQUIRE_FALSE(compiler_result.timed_out);
    REQUIRE(compiler_result.exit_status == 0);

    const auto run_result = test_support::run_process(
        {executable_path.string()}, scratch, std::chrono::seconds{10});
    INFO("program output: " << run_result.output);
    REQUIRE_FALSE(run_result.timed_out);
    CHECK(run_result.exit_status == 0);
    CHECK(run_result.output == "111 221\n");
}

TEST_CASE("using declarations compile and run", "[runtime][using][namespaces]") {
    const auto source = std::string{
        "#include <iostream>\n"
        "values: namespace = { answer: int = 42; }\n"
        "main: () -> int = {\n"
        "    using values::answer;\n"
        "    std::cout << answer << '\\n';\n"
        "    return 0;\n"
        "}\n"};
    const auto translation = cppfrontier::translator{}.translate_source(source);
    INFO(translation.cpp1);
    REQUIRE_FALSE(translation.has_errors());

    const auto compiler = std::string{CPPFRONTIER_GXX};
    if (compiler.empty()) SKIP("g++ is unavailable");

    const auto scratch = test_support::scratch_dir("cppfrontier-using");
    const auto cpp1_path = scratch / "using.cpp";
    const auto executable_path = scratch / "using";
    test_support::write_file(cpp1_path, translation.cpp1);

    const auto compiler_result = test_support::run_process({compiler, "-std=c++23", "-I",
        CPPFRONTIER_RUNTIME_INCLUDE, "-o", executable_path.string(), cpp1_path.string()}, scratch,
        std::chrono::seconds{60});
    INFO("compiler output: " << compiler_result.output);
    REQUIRE_FALSE(compiler_result.timed_out);
    REQUIRE(compiler_result.exit_status == 0);

    const auto run_result = test_support::run_process(
        {executable_path.string()}, scratch, std::chrono::seconds{10});
    INFO("program output: " << run_result.output);
    REQUIRE_FALSE(run_result.timed_out);
    CHECK(run_result.exit_status == 0);
    CHECK(run_result.output == "42\n");
}

TEST_CASE("template parameters compile and run", "[runtime][templates]") {
    const auto source = std::string{
        "#include <iostream>\n"
        "f1: <T, U>           (t: T, u: U) = t + u;\n"
        "f2: <T: type, U: type> (t: T, u: U) = t + u;\n"
        "f3: <T: _, U: _>       ()         = T + U;\n"
        "f4: <T: i8, U: i16>    ()         = T + U;\n"
        "main: () -> int = {\n"
        "    std::cout << f1(1, 1) << ' ' << f2(2, 2) << ' '\n"
        "              << f3<3, 3>() << ' ' << f4<4, 4>() << '\\n';\n"
        "    return 0;\n"
        "}\n"};
    const auto translation = cppfrontier::translator{}.translate_source(source);
    INFO(translation.cpp1);
    REQUIRE_FALSE(translation.has_errors());

    const auto compiler = std::string{CPPFRONTIER_GXX};
    if (compiler.empty()) SKIP("g++ is unavailable");

    const auto scratch = test_support::scratch_dir("cppfrontier-templates");
    const auto cpp1_path = scratch / "templates.cpp";
    const auto executable_path = scratch / "templates";
    test_support::write_file(cpp1_path, translation.cpp1);

    const auto compiler_result = test_support::run_process({compiler, "-std=c++23", "-I",
        CPPFRONTIER_RUNTIME_INCLUDE, "-o", executable_path.string(), cpp1_path.string()}, scratch,
        std::chrono::seconds{60});
    INFO("compiler output: " << compiler_result.output);
    REQUIRE_FALSE(compiler_result.timed_out);
    REQUIRE(compiler_result.exit_status == 0);

    const auto run_result = test_support::run_process(
        {executable_path.string()}, scratch, std::chrono::seconds{10});
    INFO("program output: " << run_result.output);
    REQUIRE_FALSE(run_result.timed_out);
    CHECK(run_result.exit_status == 0);
    CHECK(run_result.output == "2 4 6 8\n");
}

TEST_CASE("allocator-qualified allocation compiles and runs", "[runtime][allocation]") {
    const auto source = std::string{
        "#include \"cpp2util.h\"\n"
        "#include <iostream>\n"
        "#include <memory>\n"
        "main: () -> int = {\n"
        "    up := unique.new<int>(20);\n"
        "    sp := cpp2::shared.new<int>(22);\n"
        "    std::cout << up* + sp* << '\\n';\n"
        "    return 0;\n"
        "}\n"};
    const auto translation = cppfrontier::translator{}.translate_source(source);
    INFO(translation.cpp1);
    REQUIRE_FALSE(translation.has_errors());

    const auto compiler = std::string{CPPFRONTIER_GXX};
    if (compiler.empty()) SKIP("g++ is unavailable");

    const auto scratch = test_support::scratch_dir("cppfrontier-allocation");
    const auto cpp1_path = scratch / "allocation.cpp";
    const auto executable_path = scratch / "allocation";
    test_support::write_file(cpp1_path, translation.cpp1);

    const auto compiler_result = test_support::run_process({compiler, "-std=c++23", "-I",
        CPPFRONTIER_RUNTIME_INCLUDE, "-o", executable_path.string(), cpp1_path.string()}, scratch,
        std::chrono::seconds{60});
    INFO("compiler output: " << compiler_result.output);
    REQUIRE_FALSE(compiler_result.timed_out);
    REQUIRE(compiler_result.exit_status == 0);

    const auto run_result = test_support::run_process(
        {executable_path.string()}, scratch, std::chrono::seconds{10});
    INFO("program output: " << run_result.output);
    REQUIRE_FALSE(run_result.timed_out);
    CHECK(run_result.exit_status == 0);
    CHECK(run_result.output == "42\n");
}

TEST_CASE("cpp2::impl::owner decides which types own their data", "[runtime][last-use]") {
    const auto source = std::string{
        "#include \"cpp2util.h\"\n"
        "#include <any>\n"
        "#include <map>\n"
        "#include <memory>\n"
        "#include <string>\n"
        "#include <string_view>\n"
        "#include <vector>\n"
        "struct plain { int n; };\n"
        "struct view_member { std::string_view v; };\n"
        "struct declared { std::string_view v; };\n"
        "template <> struct cpp2::owns_data<declared> : std::false_type {};\n"
        "label: @struct type = { name: std::string; id: int; }\n"
        "viewer: @struct type = { v: std::string_view; }\n"
        "node: type = { public children: std::vector<node> = (); public name: std::string = (); }\n"
        "Base: @polymorphic_base type = { }\n"
        "struct Final final { virtual ~Final() = default; std::string s; };\n"
        "two: () -> (n: int, t: std::string_view) = { n = 1; t = \"\"; }\n"
        "using namespace cpp2::impl;\n"
        "static_assert(owner<int> && owner<std::string> && owner<label> && owner<node>);\n"
        "static_assert(owner<std::vector<std::map<int, std::string>>>);\n"
        "static_assert(owner<std::unique_ptr<label>> && owner<std::shared_ptr<Final>>);\n"
        "static_assert(!owner<int*> && !owner<std::string&> && !owner<std::string_view>);\n"
        "static_assert(!owner<viewer> && !owner<std::vector<viewer>> && !owner<two_ret>);\n"
        "static_assert(!owner<std::vector<int>::iterator> && !owner<std::any>);\n"
        "static_assert(owner<std::unique_ptr<Base>> && !owner<known_owner<std::unique_ptr<Base>>>);\n"
        "static_assert(!owner<declared>);\n"
        "static_assert(owner<plain> && owner<view_member> && owner<std::shared_ptr<void>>);\n"
        "static_assert(!owner<known_owner<plain>> && !owner<known_owner<std::shared_ptr<void>>>);\n"
        "static_assert(owner<known_owner<label>> && owner<any_owner<viewer, label>>);\n"
        "static_assert(!owner<known_owner<any_owner<viewer, plain>>>);\n"
        "main: () = { }\n"};
    const auto translation = cppfrontier::translator{}.translate_source(source);
    INFO(translation.cpp1);
    REQUIRE_FALSE(translation.has_errors());

    const auto compiler = std::string{CPPFRONTIER_GXX};
    if (compiler.empty()) SKIP("g++ is unavailable");

    const auto scratch = test_support::scratch_dir("cppfrontier-owner");
    const auto cpp1_path = scratch / "owner.cpp";
    test_support::write_file(cpp1_path, translation.cpp1);
    const auto compiler_result = test_support::run_process({compiler, "-std=c++23", "-fsyntax-only",
        "-I", CPPFRONTIER_RUNTIME_INCLUDE, cpp1_path.string()}, scratch, std::chrono::seconds{60});
    INFO("compiler output: " << compiler_result.output);
    REQUIRE_FALSE(compiler_result.timed_out);
    CHECK(compiler_result.exit_status == 0);
}

TEST_CASE("reference-forced parameters and forwarding returns compile and run", "[runtime][parameters][returns]") {
    const auto source = std::string{
        "#include <iostream>\n"
        "minimum: (in_ref left: int, in_ref right: int) -> forward_ref _ = {\n"
        "    if right < left { return right; }\n"
        "    return left;\n"
        "}\n"
        "main: () -> int = {\n"
        "    left := 41;\n"
        "    right := 42;\n"
        "    std::cout << minimum(left, right) << '\\n';\n"
        "    return 0;\n"
        "}\n"};
    const auto translation = cppfrontier::translator{}.translate_source(source);
    INFO(translation.cpp1);
    REQUIRE_FALSE(translation.has_errors());

    const auto compiler = std::string{CPPFRONTIER_GXX};
    if (compiler.empty()) SKIP("g++ is unavailable");

    const auto scratch = test_support::scratch_dir("cppfrontier-reference-forced");
    const auto cpp1_path = scratch / "reference-forced.cpp";
    const auto executable_path = scratch / "reference-forced";
    test_support::write_file(cpp1_path, translation.cpp1);

    const auto compiler_result = test_support::run_process({compiler, "-std=c++23", "-I",
        CPPFRONTIER_RUNTIME_INCLUDE, "-o", executable_path.string(), cpp1_path.string()}, scratch,
        std::chrono::seconds{60});
    INFO("compiler output: " << compiler_result.output);
    REQUIRE_FALSE(compiler_result.timed_out);
    REQUIRE(compiler_result.exit_status == 0);

    const auto run_result = test_support::run_process(
        {executable_path.string()}, scratch, std::chrono::seconds{10});
    INFO("program output: " << run_result.output);
    REQUIRE_FALSE(run_result.timed_out);
    CHECK(run_result.exit_status == 0);
    CHECK(run_result.output == "41\n");
}

TEST_CASE("range for next runs after continue and skips after break", "[runtime][loops][next]") {
    const auto source = std::string{
        "#include <iostream>\n"
        "#include <vector>\n"
        "main: () -> int = {\n"
        "    values: std::vector = (1, 2, 3);\n"
        "    count := 0;\n"
        "    for values next count += 10 do (value) {\n"
        "        if value == 2 { continue; }\n"
        "        if value == 3 { break; }\n"
        "        count += 1;\n"
        "    }\n"
        "    std::cout << count << '\\n';\n"
        "    return 0;\n"
        "}\n"};
    const auto translation = cppfrontier::translator{}.translate_source(source);
    INFO(translation.cpp1);
    REQUIRE_FALSE(translation.has_errors());
    CHECK(translation.cpp1.find("for (auto&& __cpp2_element_6_5 : CPP2_FORWARD(values))") != std::string::npos);
    CHECK(translation.cpp1.find("auto const& value = CPP2_FORWARD(__cpp2_element_6_5);") != std::string::npos);
    CHECK(translation.cpp1.find("if (__cpp2_for_break_") != std::string::npos);

    const auto compiler = std::string{CPPFRONTIER_GXX};
    if (compiler.empty()) SKIP("g++ is unavailable");

    const auto scratch = test_support::scratch_dir("cppfrontier-range-next");
    const auto cpp1_path = scratch / "range-next.cpp";
    const auto executable_path = scratch / "range-next";
    test_support::write_file(cpp1_path, translation.cpp1);

    const auto compiler_result = test_support::run_process({compiler, "-std=c++23", "-I",
        CPPFRONTIER_RUNTIME_INCLUDE, "-o", executable_path.string(), cpp1_path.string()}, scratch,
        std::chrono::seconds{60});
    INFO("compiler output: " << compiler_result.output);
    REQUIRE_FALSE(compiler_result.timed_out);
    REQUIRE(compiler_result.exit_status == 0);

    const auto run_result = test_support::run_process(
        {executable_path.string()}, scratch, std::chrono::seconds{10});
    INFO("program output: " << run_result.output);
    REQUIRE_FALSE(run_result.timed_out);
    CHECK(run_result.exit_status == 0);
    CHECK(run_result.output == "21\n");
}

TEST_CASE("range for parameter passing styles control mutation", "[runtime][loops][parameters]") {
    const auto source = std::string{
        "#include <iostream>\n"
        "#include <vector>\n"
        "main: () -> int = {\n"
        "    values: std::vector = (1, 2, 3);\n"
        "    for values do (inout value) { value *= 2; }\n"
        "    total := 0;\n"
        "    for values do (copy value) { total += value; }\n"
        "    std::cout << values[0] << values[1] << values[2] << ' '\n"
        "              << total << '\\n';\n"
        "    return 0;\n"
        "}\n"};
    const auto translation = cppfrontier::translator{}.translate_source(source);
    INFO(translation.cpp1);
    REQUIRE_FALSE(translation.has_errors());
    CHECK(translation.cpp1.find("for (auto& value : values)") != std::string::npos);
    CHECK(translation.cpp1.find("for (auto value : values)") != std::string::npos);

    const auto compiler = std::string{CPPFRONTIER_GXX};
    if (compiler.empty()) SKIP("g++ is unavailable");

    const auto scratch = test_support::scratch_dir("cppfrontier-range-parameters");
    const auto cpp1_path = scratch / "range-parameters.cpp";
    const auto executable_path = scratch / "range-parameters";
    test_support::write_file(cpp1_path, translation.cpp1);

    const auto compiler_result = test_support::run_process({compiler, "-std=c++23", "-I",
        CPPFRONTIER_RUNTIME_INCLUDE, "-o", executable_path.string(), cpp1_path.string()}, scratch,
        std::chrono::seconds{60});
    INFO("compiler output: " << compiler_result.output);
    REQUIRE_FALSE(compiler_result.timed_out);
    REQUIRE(compiler_result.exit_status == 0);

    const auto run_result = test_support::run_process(
        {executable_path.string()}, scratch, std::chrono::seconds{10});
    INFO("program output: " << run_result.output);
    REQUIRE_FALSE(run_result.timed_out);
    CHECK(run_result.exit_status == 0);
    CHECK(run_result.output == "246 12\n");
}

TEST_CASE("unbraced range-for bodies execute and honor next", "[runtime][loops][upstream-1426]") {
    const auto source = std::string{
        "#include <iostream>\n"
        "#include <vector>\n"
        "main: () -> int = {\n"
        "    values: std::vector = (0, 1, 2, 3);\n"
        "    count := 0;\n"
        "    for values next count += 10 do (value)\n"
        "    if value % 2 == 0 { count += value; }\n"
        "    std::cout << count << '\\n';\n"
        "    return 0;\n"
        "}\n"};
    const auto translation = cppfrontier::translator{}.translate_source(source);
    INFO(translation.cpp1);
    REQUIRE_FALSE(translation.has_errors());

    const auto compiler = std::string{CPPFRONTIER_GXX};
    if (compiler.empty()) SKIP("g++ is unavailable");

    const auto scratch = test_support::scratch_dir("cppfrontier-unbraced-range");
    const auto cpp1_path = scratch / "unbraced-range.cpp";
    const auto executable_path = scratch / "unbraced-range";
    test_support::write_file(cpp1_path, translation.cpp1);

    const auto compiler_result = test_support::run_process({compiler, "-std=c++23", "-I",
        CPPFRONTIER_RUNTIME_INCLUDE, "-o", executable_path.string(), cpp1_path.string()}, scratch,
        std::chrono::seconds{60});
    INFO("compiler output: " << compiler_result.output);
    REQUIRE_FALSE(compiler_result.timed_out);
    REQUIRE(compiler_result.exit_status == 0);

    const auto run_result = test_support::run_process(
        {executable_path.string()}, scratch, std::chrono::seconds{10});
    INFO("program output: " << run_result.output);
    REQUIRE_FALSE(run_result.timed_out);
    CHECK(run_result.exit_status == 0);
    CHECK(run_result.output == "42\n");
}

TEST_CASE("postfix pointer dereference preserves increment semantics",
          "[runtime][expressions][pointers]") {
    const auto source = std::string{
        "#define CPP2_INCLUDE_STD Yes\n"
        "#include \"cpp2util.h\"\n"
        "#include <iostream>\n"
        "main: () -> int = {\n"
        "    value := new<int>(0);\n"
        "    value*++;\n"
        "    std::cout << value* << '\\n';\n"
        "    return 0;\n"
        "}\n"};
    const auto translation = cppfrontier::translator{}.translate_source(source);
    INFO(translation.cpp1);
    REQUIRE_FALSE(translation.has_errors());
    CHECK(translation.cpp1.find("++*cpp2::impl::assert_not_null(value)") != std::string::npos);

    const auto compiler = std::string{CPPFRONTIER_GXX};
    if (compiler.empty()) SKIP("g++ is unavailable");

    const auto scratch = test_support::scratch_dir("cppfrontier-pointer-increment");
    const auto cpp1_path = scratch / "pointer-increment.cpp";
    const auto executable_path = scratch / "pointer-increment";
    test_support::write_file(cpp1_path, translation.cpp1);

    const auto compiler_result = test_support::run_process({compiler, "-std=c++23", "-I",
        CPPFRONTIER_RUNTIME_INCLUDE, "-o", executable_path.string(), cpp1_path.string()}, scratch,
        std::chrono::seconds{60});
    INFO("compiler output: " << compiler_result.output);
    REQUIRE_FALSE(compiler_result.timed_out);
    REQUIRE(compiler_result.exit_status == 0);

    const auto run_result = test_support::run_process(
        {executable_path.string()}, scratch, std::chrono::seconds{10});
    INFO("program output: " << run_result.output);
    REQUIRE_FALSE(run_result.timed_out);
    CHECK(run_result.exit_status == 0);
    CHECK(run_result.output == "1\n");
}

TEST_CASE("postfix address-of creates a usable pointer",
          "[runtime][expressions][address-of]") {
    const auto source = std::string{
        "read: (value: *int) -> int = value*;\n"
        "main: () -> int = {\n"
        "    value := 4;\n"
        "    pointer := value&;\n"
        "    pointer* += 1;\n"
        "    if read(pointer) == 5 { return 0; } return 1;\n"
        "}\n"};
    const auto translation = cppfrontier::translator{}.translate_source(source);
    INFO(translation.cpp1);
    REQUIRE_FALSE(translation.has_errors());
    CHECK(translation.cpp1.find("&(value)") != std::string::npos);

    const auto compiler = std::string{CPPFRONTIER_GXX};
    if (compiler.empty()) SKIP("g++ is unavailable");

    const auto scratch = test_support::scratch_dir("cppfrontier-address-of");
    const auto cpp1_path = scratch / "address-of.cpp";
    const auto executable_path = scratch / "address-of";
    test_support::write_file(cpp1_path, translation.cpp1);

    const auto compiler_result = test_support::run_process({compiler, "-std=c++23", "-I",
        CPPFRONTIER_RUNTIME_INCLUDE, "-o", executable_path.string(), cpp1_path.string()}, scratch,
        std::chrono::seconds{60});
    INFO("compiler output: " << compiler_result.output);
    REQUIRE_FALSE(compiler_result.timed_out);
    REQUIRE(compiler_result.exit_status == 0);

    const auto run_result = test_support::run_process(
        {executable_path.string()}, scratch, std::chrono::seconds{10});
    INFO("program output: " << run_result.output);
    REQUIRE_FALSE(run_result.timed_out);
    CHECK(run_result.exit_status == 0);
}

TEST_CASE("main args receives the Cpp1 command line", "[runtime][main][parameters]") {
    const auto source = std::string{
        "#define CPP2_INCLUDE_STD Yes\n"
        "#include \"cpp2util.h\"\n"
        "#include <iostream>\n"
        "main: (args) -> int = {\n"
        "    std::cout << args.ssize() << ':' << args[0] << '\\n';\n"
        "    return 0;\n"
        "}\n"};
    const auto translation = cppfrontier::translator{}.translate_source(source);
    INFO(translation.cpp1);
    REQUIRE_FALSE(translation.has_errors());
    CHECK(translation.cpp1.find("auto main(int const argc_, char** argv_) -> int") !=
          std::string::npos);
    CHECK(translation.cpp1.find("auto const args = cpp2::make_args(argc_, argv_);") !=
          std::string::npos);

    const auto compiler = std::string{CPPFRONTIER_GXX};
    if (compiler.empty()) SKIP("g++ is unavailable");

    const auto scratch = test_support::scratch_dir("cppfrontier-main-args");
    const auto cpp1_path = scratch / "main_args.cpp";
    const auto executable_path = scratch / "main_args";
    test_support::write_file(cpp1_path, translation.cpp1);

    const auto compiler_result = test_support::run_process({compiler, "-std=c++23", "-I",
        CPPFRONTIER_RUNTIME_INCLUDE, "-o", executable_path.string(), cpp1_path.string()}, scratch,
        std::chrono::seconds{60});
    INFO("compiler output: " << compiler_result.output);
    REQUIRE_FALSE(compiler_result.timed_out);
    REQUIRE(compiler_result.exit_status == 0);

    const auto run_result = test_support::run_process(
        {executable_path.string(), "first", "second"}, scratch, std::chrono::seconds{10});
    INFO("program output: " << run_result.output);
    REQUIRE_FALSE(run_result.timed_out);
    CHECK(run_result.exit_status == 0);
    CHECK(run_result.output == "3:" + executable_path.string() + "\n");
}

TEST_CASE("function types compile and run in documented forms",
          "[runtime][types][functions]") {
    const auto source = std::string{
        "decorate_int: (i: i32) -> std::string = \"--> (i)$ <--\";\n"
        "main: () -> int = {\n"
        "    pf1: std::function< (i: i32) -> std::string > = decorate_int&;\n"
        "    pf2: * (i: i32) -> std::string = decorate_int&;\n"
        "    std::cout << pf1(123) << '\\n' << pf2(456) << '\\n';\n"
        "    return 0;\n"
        "}\n"};
    const auto translation = cppfrontier::translator{}.translate_source(source);
    INFO(translation.cpp1);
    for (const auto& diagnostic : translation.diagnostics) {
        INFO(diagnostic.code << ": " << diagnostic.message);
    }
    REQUIRE_FALSE(translation.has_errors());
    CHECK(translation.cpp1.find(
        "std::function<std::string(cpp2::impl::in<int> i)> pf1") != std::string::npos);
    CHECK(translation.cpp1.find(
        "std::string(*pf2)(cpp2::impl::in<int> i)") != std::string::npos);

    const auto compiler = std::string{CPPFRONTIER_GXX};
    if (compiler.empty()) SKIP("g++ is unavailable");

    const auto scratch = test_support::scratch_dir("cppfrontier-function-types");
    const auto cpp1_path = scratch / "function_types.cpp";
    const auto executable_path = scratch / "function_types";
    test_support::write_file(cpp1_path, translation.cpp1);

    const auto compiled = test_support::run_process({compiler, "-std=c++23", "-I",
        CPPFRONTIER_RUNTIME_INCLUDE, "-o", executable_path.string(), cpp1_path.string()}, scratch,
        std::chrono::seconds{60});
    INFO("compiler output: " << compiled.output);
    REQUIRE_FALSE(compiled.timed_out);
    REQUIRE(compiled.exit_status == 0);

    const auto run = test_support::run_process(
        {executable_path.string()}, scratch, std::chrono::seconds{10});
    INFO("program output: " << run.output);
    REQUIRE_FALSE(run.timed_out);
    CHECK(run.exit_status == 0);
    CHECK(run.output == "--> 123 <--\n--> 456 <--\n");
}

TEST_CASE("a dereference of a class with a unary * and a bool test is checked to test true",
          "[runtime][safety][null]") {
    const auto source = std::string{
        "template<class T> struct observer { T* p = nullptr; T& operator*() const { return *p; }\n"
        "    explicit operator bool() const { return p; } bool operator==(const observer&) const = default; };\n"
        "struct boxed { int v = 0; int operator*() const { return v; } bool operator==(const boxed&) const = default; };\n"
        "struct valued { int v = 0; int operator*() const { return v; } explicit operator bool() const { return true; }\n"
        "    bool operator==(const valued&) const = default; };\n"
        "static_assert(cpp2::impl::Nullable<observer<int>> && cpp2::impl::Nullable<valued>);\n"
        "static_assert(!cpp2::impl::Nullable<boxed> && !cpp2::impl::Nullable<std::vector<int>::iterator>);\n"
        "main: (args) -> int = {\n"
        "    x := 7;\n"
        "    h: observer<int> = ();\n"
        "    if args.ssize() == 1 { h.p = x&; }\n"
        "    v: std::vector<int> = (5);\n"
        "    zero: valued = ();\n"
        "    return h* + v.begin()* + zero*;\n"
        "}\n"};
    const auto translated = cppfrontier::translator{}.translate_source(source);
    INFO(translated.cpp1);
    REQUIRE_FALSE(translated.has_errors());

    const auto compiler = std::string{CPPFRONTIER_GXX};
    if (compiler.empty()) SKIP("g++ is unavailable");

    const auto scratch = test_support::scratch_dir("cppfrontier-nullable-check");
    const auto cpp1_path = scratch / "nullable_check.cpp";
    const auto executable_path = scratch / "nullable_check";
    test_support::write_file(cpp1_path, translated.cpp1);
    const auto compiled = test_support::run_process({compiler, "-std=c++23", "-I",
        CPPFRONTIER_RUNTIME_INCLUDE, "-o", executable_path.string(), cpp1_path.string()}, scratch,
        std::chrono::seconds{60});
    INFO("compiler output: " << compiled.output);
    REQUIRE_FALSE(compiled.timed_out);
    REQUIRE(compiled.exit_status == 0);

    const auto valid = test_support::run_process({executable_path.string()}, scratch, std::chrono::seconds{10});
    INFO("program output: " << valid.output);
    CHECK(valid.exit_status == 12);
    const auto null = test_support::run_process({executable_path.string(), "null"}, scratch,
                                                std::chrono::seconds{10});
    INFO("program output: " << null.output);
    CHECK(null.exit_status != 12);
    CHECK(null.output.find("null dereference") != std::string::npos);

    auto options = cppfrontier::translation_options{};
    options.check_null_dereference = false;
    const auto unchecked = cppfrontier::translator{}.translate_source(source, options);
    CHECK(unchecked.cpp1.find("assert_not_null") == std::string::npos);
}

TEST_CASE("integer division and modulo are checked at run time",
          "[runtime][expressions][division][safety]") {
    const auto translated = cppfrontier::translator{}.translate_source(
        "main: () -> int = {\n"
        "    zero := 0;\n"
        "    seven := 7;\n"
        "    return seven / zero;\n"
        "}\n");
    INFO(translated.cpp1);
    REQUIRE_FALSE(translated.has_errors());
    CHECK(translated.cpp1.find("CPP2_ASSERT_NOT_ZERO_OP(CPP2_TYPEOF(cpp2::move(seven)),/,cpp2::move(zero))") !=
          std::string::npos);

    const auto compiler = std::string{CPPFRONTIER_GXX};
    if (compiler.empty()) SKIP("g++ is unavailable");

    const auto scratch = test_support::scratch_dir("cppfrontier-division-check");
    const auto cpp1_path = scratch / "division_check.cpp";
    const auto executable_path = scratch / "division_check";
    test_support::write_file(cpp1_path, translated.cpp1);

    const auto compiled = test_support::run_process({compiler, "-std=c++23", "-I",
        CPPFRONTIER_RUNTIME_INCLUDE, "-o", executable_path.string(), cpp1_path.string()}, scratch,
        std::chrono::seconds{60});
    INFO("compiler output: " << compiled.output);
    REQUIRE_FALSE(compiled.timed_out);
    REQUIRE(compiled.exit_status == 0);

    const auto run = test_support::run_process(
        {executable_path.string()}, scratch, std::chrono::seconds{10});
    INFO("program output: " << run.output);
    REQUIRE_FALSE(run.timed_out);
    CHECK(run.exit_status != 0);

    const auto unchecked = cppfrontier::translator{}.translate_source(
        "main: () -> int = {\n"
        "    divisor := 3;\n"
        "    value := 12;\n"
        "    value /= divisor;\n"
        "    value %= 5;\n"
        "    return value;\n"
        "}\n");
    CHECK(unchecked.cpp1.find("value /= CPP2_ASSERT_NOT_ZERO") != std::string::npos);
    CHECK(unchecked.cpp1.find("value %= CPP2_ASSERT_NOT_ZERO_LITERAL") != std::string::npos);

    const auto trusted = cppfrontier::translator{}.translate_source(
        "main: () -> int = {\n"
        "    divisor := 1;\n"
        "    value := unchecked_div(1, divisor);\n"
        "    return value / 1;\n"
        "}\n");
    INFO(trusted.cpp1);
    REQUIRE_FALSE(trusted.has_errors());
    CHECK(trusted.cpp1.find("cpp2::unchecked_div(1, cpp2::move(divisor))") != std::string::npos);
    CHECK(trusted.cpp1.find("CPP2_ASSERT_NOT_ZERO_LITERAL_OP(CPP2_TYPEOF(cpp2::move(value)),/,1)") !=
          std::string::npos);
    test_support::write_file(cpp1_path, trusted.cpp1);
    const auto trusted_compiled = test_support::run_process({compiler, "-std=c++23", "-I",
        CPPFRONTIER_RUNTIME_INCLUDE, "-o", executable_path.string(), cpp1_path.string()}, scratch,
        std::chrono::seconds{60});
    INFO("compiler output: " << trusted_compiled.output);
    REQUIRE_FALSE(trusted_compiled.timed_out);
    REQUIRE(trusted_compiled.exit_status == 0);
    const auto trusted_run = test_support::run_process(
        {executable_path.string()}, scratch, std::chrono::seconds{10});
    INFO("program output: " << trusted_run.output);
    REQUIRE_FALSE(trusted_run.timed_out);
    CHECK(trusted_run.exit_status == 1);

    auto options = cppfrontier::translation_options{};
    options.check_division_by_zero = false;
    const auto disabled = cppfrontier::translator{}.translate_source(
        "main: () -> int = { divisor := 3; return 12 / divisor; }\n", options);
    REQUIRE_FALSE(disabled.has_errors());
    CHECK(disabled.cpp1.find("CPP2_ASSERT_NOT_ZERO") == std::string::npos);
}

TEST_CASE("restricted runtime options compile with matching compiler flags",
          "[runtime][options][exceptions][rtti]") {
    auto options = cppfrontier::translation_options{};
    options.exceptions = false;
    options.rtti = false;
    const auto translated = cppfrontier::translator{}.translate_source(
        "main: () -> int = { return 0; }\n", options);
    INFO(translated.cpp1);
    REQUIRE_FALSE(translated.has_errors());

    const auto exceptions = translated.cpp1.find("#define CPP2_NO_EXCEPTIONS");
    const auto rtti = translated.cpp1.find("#define CPP2_NO_RTTI");
    const auto support_header = translated.cpp1.find("#include \"cpp2util.h\"");
    REQUIRE(exceptions != std::string::npos);
    REQUIRE(rtti != std::string::npos);
    REQUIRE(support_header != std::string::npos);
    CHECK(exceptions < support_header);
    CHECK(rtti < support_header);

    const auto compiler = std::string{CPPFRONTIER_GXX};
    if (compiler.empty()) SKIP("g++ is unavailable");

    const auto scratch = test_support::scratch_dir("cppfrontier-restricted-runtime");
    const auto cpp1_path = scratch / "restricted_runtime.cpp";
    const auto executable_path = scratch / "restricted_runtime";
    test_support::write_file(cpp1_path, translated.cpp1);

    const auto compiled = test_support::run_process({compiler, "-std=c++23", "-fno-exceptions",
        "-fno-rtti", "-I", CPPFRONTIER_RUNTIME_INCLUDE, "-o", executable_path.string(),
        cpp1_path.string()}, scratch, std::chrono::seconds{60});
    INFO("compiler output: " << compiled.output);
    REQUIRE_FALSE(compiled.timed_out);
    REQUIRE(compiled.exit_status == 0);

    const auto run = test_support::run_process(
        {executable_path.string()}, scratch, std::chrono::seconds{10});
    INFO("program output: " << run.output);
    REQUIRE_FALSE(run.timed_out);
    CHECK(run.exit_status == 0);
}

TEST_CASE("an as or is downcast of a polymorphic type without RTTI says it cannot be checked",
          "[runtime][as][rtti][hunt]") {
    const auto compiler = std::string{CPPFRONTIER_GXX};
    if (compiler.empty()) SKIP("g++ is unavailable");
    const auto scratch = test_support::scratch_dir("cppfrontier-as-no-rtti");
    auto options = cppfrontier::translation_options{};
    options.rtti = false;
    REQUIRE(options.experiments.enable("condition-bindings"));
    const auto source = std::string{
        "A: @polymorphic_base type = { f: (virtual this) -> int = 1; }\n"
        "B: type = { this: A = (); f: (override this) -> int = 2; }\n"
        "main: () -> int = {\n    b: B = ();\n    pa: *A = b&;\n"
        "    std::cout << (b as A).f() << (pa* is A);\n"
        // A type query is static: a downcast is false without a test.
        "    static_assert(!(A is B) && !(type *A is *B) && (B is A));\n"};
    const auto compile = [&](const std::string& last) {
        const auto translated = cppfrontier::translator{}.translate_source(
            source + last + "    return 0;\n}\n", options);
        REQUIRE_FALSE(translated.has_errors());
        const auto cpp1_path = scratch / "as_no_rtti.cpp";
        test_support::write_file(cpp1_path, translated.cpp1);
        return test_support::run_process({compiler, "-std=c++23", "-fno-rtti", "-fsyntax-only",
            "-I", CPPFRONTIER_RUNTIME_INCLUDE, cpp1_path.string()}, scratch,
            std::chrono::seconds{60});
    };
    {
        const auto compiled = compile("");
        INFO("compiler output: " << compiled.output);
        CHECK(compiled.exit_status == 0);
    }
    // A pattern's binding is `pa* as B` too (experiments `patterns` and
    // `condition-bindings`).
    for (const auto* cast : {"std::cout << (pa* as B).f();", "std::cout << (pa as *B)*.f();",
                             "std::cout << (pa* as const B).f();",
                             "std::cout << inspect pa* -> int { is B as c = c.f(); is _ = 0; };",
                             "if pa* is B as c { std::cout << c.f(); }",
                             "std::cout << (pa* is B);", "std::cout << (pa is *B);",
                             "std::cout << inspect pa* -> int { is B = 1; is _ = 0; };"}) {
        CAPTURE(cast);
        const auto compiled = compile(std::string{"    "} + cast + "\n");
        INFO("compiler output: " << compiled.output);
        REQUIRE_FALSE(compiled.timed_out);
        CHECK(compiled.exit_status != 0);
        // The first error is a static assertion of 'as' or 'is'.
        const auto line = test_support::first_error_line(compiled.output);
        CHECK((line.find("'as' cannot check a downcast with -fno-rtti") != std::string::npos ||
               line.find("'is' cannot test a downcast with -fno-rtti") != std::string::npos));
    }
}

TEST_CASE("an is downcast from a class without a virtual function says it cannot be tested",
          "[runtime][is][hunt]") {
    const auto compiler = std::string{CPPFRONTIER_GXX};
    if (compiler.empty()) SKIP("g++ is unavailable");
    const auto scratch = test_support::scratch_dir("cppfrontier-is-not-polymorphic");
    const auto source = std::string{
        "A: type = { public a: int = 1; }\n"
        "B: type = { this: A = (); }\n"
        "main: () -> int = {\n    b: B = ();\n    pa: *A = b&;\n"
        "    std::cout << (b is A) << (pa is *A);\n"
        "    static_assert(!(A is B) && !(type *A is *B) && (B is A));\n"};
    const auto compile = [&](const std::string& last) {
        const auto translated = cppfrontier::translator{}.translate_source(
            source + last + "    return 0;\n}\n", {});
        REQUIRE_FALSE(translated.has_errors());
        const auto cpp1_path = scratch / "is_not_polymorphic.cpp";
        test_support::write_file(cpp1_path, translated.cpp1);
        return test_support::run_process({compiler, "-std=c++23", "-fsyntax-only",
            "-I", CPPFRONTIER_RUNTIME_INCLUDE, cpp1_path.string()}, scratch,
            std::chrono::seconds{60});
    };
    {
        const auto compiled = compile("");
        INFO("compiler output: " << compiled.output);
        CHECK(compiled.exit_status == 0);
    }
    for (const auto* test : {"std::cout << (pa* is B);", "std::cout << (pa is *B);",
                             "std::cout << inspect pa* -> int { is B = 1; is _ = 0; };"}) {
        CAPTURE(test);
        const auto compiled = compile(std::string{"    "} + test + "\n");
        INFO("compiler output: " << compiled.output);
        REQUIRE_FALSE(compiled.timed_out);
        CHECK(compiled.exit_status != 0);
        const auto line = test_support::first_error_line(compiled.output);
        CHECK(line.find("'is' cannot test a downcast from a class that is not polymorphic") !=
              std::string::npos);
    }
}

TEST_CASE("a failed as without exceptions reports the line of the as", "[runtime][as][exceptions][hunt]") {
    const auto compiler = std::string{CPPFRONTIER_GXX};
    if (compiler.empty()) SKIP("g++ is unavailable");
    const auto scratch = test_support::scratch_dir("cppfrontier-as-no-exceptions");
    auto options = cppfrontier::translation_options{};
    options.exceptions = false;
    for (const auto* cast : {"v as std::string", "a as long", "o as int", "e as int",
                             "f as std::unexpected<std::string>"}) {
        CAPTURE(cast);
        const auto translated = cppfrontier::translator{}.translate_source(
            std::string{"main: () = {\n"
                        "    v: std::variant<int, std::string> = 3;\n"
                        "    a: std::any = 1;\n"
                        "    o: std::optional<int> = ();\n"
                        "    e: std::expected<int, std::string> = std::unexpected<std::string>(\"e\");\n"
                        "    f: std::expected<int, std::string> = 2;\n"
                        "    _ = "} + cast + ";\n}\n", options);
        REQUIRE_FALSE(translated.has_errors());
        const auto cpp1_path = scratch / "as_no_exceptions.cpp";
        const auto executable_path = scratch / "as_no_exceptions";
        test_support::write_file(cpp1_path, translated.cpp1);
        const auto compiled = test_support::run_process({compiler, "-std=c++23", "-fno-exceptions",
            "-I", CPPFRONTIER_RUNTIME_INCLUDE, "-o", executable_path.string(),
            cpp1_path.string()}, scratch, std::chrono::seconds{60});
        INFO("compiler output: " << compiled.output);
        REQUIRE(compiled.exit_status == 0);
        const auto run = test_support::run_process(
            {executable_path.string()}, scratch, std::chrono::seconds{10});
        INFO("program output: " << run.output);
        CHECK(run.exit_status != 0);
        CHECK(run.output.find("(7) int main(): Type safety violation") != std::string::npos);
    }
}

TEST_CASE("an as with no conversion, or narrowing to a class with a value_type, says no safe "
          "cast is available", "[runtime][as][hunt]") {
    const auto compiler = std::string{CPPFRONTIER_GXX};
    if (compiler.empty()) SKIP("g++ is unavailable");
    const auto scratch = test_support::scratch_dir("cppfrontier-as-value-type");
    for (const auto* cast : {"x as std::optional<u8>", "300 as std::optional<u8>", "s as int",
             "e as double"}) {
        CAPTURE(cast);
        const auto translated = cppfrontier::translator{}.translate_source(
            std::string{"S: type = { }\nE: @enum type = { a; }\n"
                        "main: () = {\n    x := 5;\n    s: S = ();\n    e := E::a;\n    o := "} +
            cast + ";\n}\n");
        REQUIRE_FALSE(translated.has_errors());
        const auto cpp1_path = scratch / "as_value_type.cpp";
        test_support::write_file(cpp1_path, translated.cpp1);
        const auto compiled = test_support::run_process({compiler, "-std=c++23", "-fsyntax-only",
            "-I", CPPFRONTIER_RUNTIME_INCLUDE, cpp1_path.string()}, scratch,
            std::chrono::seconds{60});
        INFO("compiler output: " << compiled.output);
        REQUIRE_FALSE(compiled.timed_out);
        CHECK(compiled.exit_status != 0);
        // The first error is the static assertion.
        CHECK(test_support::first_error_line(compiled.output).find(
                  "No safe 'as' cast available") != std::string::npos);
        CHECK(compiled.output.find("inconsistent deduction") == std::string::npos);
    }
}

TEST_CASE("a failed UFCS call or as is one coded error even where its value is used",
          "[runtime][ufcs][as]") {
    const auto scratch = test_support::scratch_dir("cppfrontier-idiom-fails-once");
    const auto cases = std::array<std::pair<const char*, const char*>, 5>{{
        {"p: point = ();\n    p.frob(1);", "cpp2:ufcs-no-viable:"},
        {"s: std::string = \"a\";\n    n := s.frob();\n    std::cout << n + 1 << n.size();",
         "cpp2:ufcs-no-viable:"},
        {"show(1);", "cpp2:ufcs-no-viable:"},
        {"v: std::vector<int> = ();\n    s := v as std::string;\n    std::cout << s.size();",
         "cpp2:as-no-conversion:"},
        {"big: i64 = 5;\n    small := big as i32;\n    std::cout << small + 1;", "cpp2:as-narrowing:"},
    }};
    const auto clang =
        (std::filesystem::path{CPPFRONTIER_LLVM_DWARFDUMP}.parent_path() / "clang++").string();
    for (const auto& [body, code] : cases) {
        CAPTURE(body);
        const auto translated = cppfrontier::translator{}.translate_source(
            std::string{"point: @struct type = { x: int = 0; }\nshow: <T> (x: T) = { x.frob(); }\n"
                        "main: () = {\n    "} + body + "\n}\n");
        REQUIRE_FALSE(translated.has_errors());
        const auto cpp1_path = scratch / "idiom_fails_once.cpp";
        test_support::write_file(cpp1_path, translated.cpp1);
        for (const auto& compiler : {std::string{CPPFRONTIER_GXX}, clang}) {
            CAPTURE(compiler);
            const auto compiled = test_support::run_process({compiler, "-std=c++23",
                "-fsyntax-only", "-I", CPPFRONTIER_RUNTIME_INCLUDE, cpp1_path.string()}, scratch,
                std::chrono::seconds{60});
            INFO("compiler output: " << compiled.output);
            REQUIRE_FALSE(compiled.timed_out);
            CHECK(compiled.exit_status != 0);
            auto errors = 0;
            for (auto at = compiled.output.find(" error: "); at != std::string::npos;
                 at = compiled.output.find(" error: ", at + 1)) {
                ++errors;
            }
            CHECK(errors == 1);
            CHECK(test_support::first_error_line(compiled.output).find(code) != std::string::npos);
            // The assertion's condition names the function
            if (std::string_view{code} == "cpp2:ufcs-no-viable:") {
                CHECK(compiled.output.find("{\"frob\"}") != std::string::npos);
            }
        }
    }
}

TEST_CASE("a runtime check that fails in a constant evaluation names the constant-evaluation "
          "violation", "[runtime][as][hunt]") {
    const auto compiler = std::string{CPPFRONTIER_GXX};
    if (compiler.empty()) SKIP("g++ is unavailable");
    const auto scratch = test_support::scratch_dir("cppfrontier-constant-check");
    for (const auto* body : {"x as u32", "x / (x + 3)", "std::array<int, 2>()[x + 5]"}) {
        CAPTURE(body);
        const auto translated = cppfrontier::translator{}.translate_source(
            std::string{"f: (x: i32) -> i64 == "} + body +
            ";\nmain: () = {\n    a: std::array<int, f(-3)> = ();\n    _ = a;\n}\n");
        REQUIRE_FALSE(translated.has_errors());
        const auto cpp1_path = scratch / "constant_check.cpp";
        test_support::write_file(cpp1_path, translated.cpp1);
        const auto compiled = test_support::run_process({compiler, "-std=c++23", "-fsyntax-only",
            "-I", CPPFRONTIER_RUNTIME_INCLUDE, cpp1_path.string()}, scratch,
            std::chrono::seconds{60});
        INFO("compiler output: " << compiled.output);
        REQUIRE_FALSE(compiled.timed_out);
        CHECK(compiled.exit_status != 0);
        CHECK(test_support::first_error_line(compiled.output).find(
                  "contract_violation_in_constant_evaluation") != std::string::npos);
    }
}

TEST_CASE("a literal returned to a type parameter that is a reference says it would dangle",
          "[runtime][returns][hunt]") {
    const auto compiler = std::string{CPPFRONTIER_GXX};
    if (compiler.empty()) SKIP("g++ is unavailable");
    const auto scratch = test_support::scratch_dir("cppfrontier-return-constant-reference");
    const auto translated = cppfrontier::translator{}.translate_source(
        "one: <T> () -> T = (1);\n"
        "main: () = { x := one<cpp1_ref<const int>>(); std::cout << x; }\n");
    REQUIRE_FALSE(translated.has_errors());
    const auto cpp1_path = scratch / "return_constant_reference.cpp";
    test_support::write_file(cpp1_path, translated.cpp1);
    const auto compiled = test_support::run_process({compiler, "-std=c++23", "-fsyntax-only",
        "-I", CPPFRONTIER_RUNTIME_INCLUDE, cpp1_path.string()}, scratch,
        std::chrono::seconds{60});
    INFO("compiler output: " << compiled.output);
    REQUIRE_FALSE(compiled.timed_out);
    CHECK(compiled.exit_status != 0);
    CHECK(compiled.output.find("a reference initialized from a temporary would dangle") !=
          std::string::npos);
}

TEST_CASE("is, as and base assignments that cannot apply are static assertions",
          "[runtime][is][as][hunt]") {
    const auto compiler = std::string{CPPFRONTIER_GXX};
    if (compiler.empty()) SKIP("g++ is unavailable");
    const auto scratch = test_support::scratch_dir("cppfrontier-is-as-assertions");
    struct example {
        const char* source;
        const char* message;
    };
    constexpr auto value_message = "value cannot be compared with the subject";
    constexpr auto optional_message = "'as' a type the std::optional cannot hold - write "
        "o.has_value() to test for a value, or (o as V) as T to convert the V it holds";
    constexpr auto bool_message = "'as bool' of an integer is not a test - write x != 0";
    for (const auto& [source, message] : {
             // A value query outside generic code, also as an inspect alternative
             example{"S: type = { operator=: (out this) = { } }\n"
                     "main: () = { s: S = (); _ = s is (1); }\n", value_message},
             example{"main: () = { i := 1; _ = inspect i -> int { is (\"x\") = 1; is _ = 0; }; }\n",
                     value_message},
             example{"main: () = { v: std::variant<int> = 1; _ = v is (\"x\"); }\n", value_message},
             // A std::any holds no array or std::any
             example{"main: () = { a: std::any = 1; _ = a is (\"hi\"); }\n", value_message},
             example{"main: () = { a: std::any = 1; b: std::any = 1; _ = a is (b); }\n",
                     value_message},
             // `as` a type a std::optional cannot hold
             example{"main: () = { o: std::optional<int> = 3; _ = o as bool; }\n",
                     optional_message},
             example{"main: () = { o: std::optional<int> = 3; _ = o as std::any; }\n",
                     optional_message},
             // An integer `as bool`, also a literal
             example{"main: () = { i: u8 = 1; _ = i as bool; }\n", bool_message},
             example{"main: () = { _ = 1 as bool; }\n", bool_message},
             // A pointer `as bool`
             example{"main: () = { i := 1; p: *int = i&; _ = p as bool; }\n",
                     "'as bool' of a pointer is not a test - write p != nullptr"},
             // A raw pointer `as` a smart pointer, which would take ownership
             example{"main: () = { p: *int = new<int>(1).release(); _ = p as std::unique_ptr<int>; }\n",
                     "'as' does not take ownership of a raw pointer"},
             example{"main: () = { p: *int = new<int>(1).release(); _ = p as std::shared_ptr<int>; }\n",
                     "'as' does not take ownership of a raw pointer"},
             // An abstract base set from a value it has no assignment from
             example{"B: type = {\n"
                     "    operator=: (out this) = { }\n"
                     "    operator=: (out this, that) = { }\n"
                     "    operator=: (out this, n: int) = { }\n"
                     "    f: (virtual this) -> int;\n"
                     "}\n"
                     "D: type = {\n"
                     "    this: B = ();\n"
                     "    operator=: (out this) = { }\n"
                     "    operator=: (inout this, n: int) = { B = (n); }\n"
                     "    f: (override this) -> int = 1;\n"
                     "}\n"
                     "main: () = { d: D = (); d = 3; }\n",
                     "an abstract base is set from one value only by an assignment it declares"},
         }) {
        CAPTURE(source);
        const auto translated = cppfrontier::translator{}.translate_source(source);
        REQUIRE_FALSE(translated.has_errors());
        const auto cpp1_path = scratch / "is_as_assertion.cpp";
        test_support::write_file(cpp1_path, translated.cpp1);
        const auto compiled = test_support::run_process({compiler, "-std=c++23", "-fsyntax-only",
            "-I", CPPFRONTIER_RUNTIME_INCLUDE, cpp1_path.string()}, scratch,
            std::chrono::seconds{60});
        INFO("compiler output: " << compiled.output);
        REQUIRE_FALSE(compiled.timed_out);
        CHECK(compiled.exit_status != 0);
        // The first error is the static assertion.
        CHECK(test_support::first_error_line(compiled.output).find(message) != std::string::npos);
    }
}

TEST_CASE("a conversion T(x) of a fundamental, standard integer alias or pointer type does not reinterpret or cast away const",
          "[runtime][as][hunt]") {
    const auto compiler = std::string{CPPFRONTIER_GXX};
    if (compiler.empty()) SKIP("g++ is unavailable");
    const auto scratch = test_support::scratch_dir("cppfrontier-fundamental-conversion");
    for (const auto* source : {
             "main: () = { i := 1; p: *int = i&; _ = i64(p); }\n",
             "main: () = { i := 1; p: *int = i&; _ = p.u64(); }\n",
             "main: () = { i := 1; p: *int = i&; _ = std::uintptr_t(p); }\n",
             "U: type == std::uintptr_t;\n"
             "main: () = { i := 1; p: *int = i&; _ = U(p); }\n",
             "main: () = { i := 1; p: *int = i&; _ = p.std::uintptr_t(); }\n",
             "I: type == i64;\n"
             "main: () = { i := 1; p: *int = i&; _ = p.I(); }\n",
             "P: type == *int;\n"
             "main: () = { i: const int = 1; p: *const int = i&; _ = p.P(); }\n",
             "P: type == *int;\n"
             "main: () = { i: const int = 1; p: *const int = i&; _ = P(p); }\n",
             "using P = int*;\n"
             "main: () = { i: const int = 1; p: *const int = i&; _ = P(p); }\n",
             "typedef long L;\n"
             "main: () = { i := 1; p: *int = i&; _ = p.L(); }\n",
         }) {
        CAPTURE(source);
        const auto translated = cppfrontier::translator{}.translate_source(source);
        REQUIRE_FALSE(translated.has_errors());
        const auto cpp1_path = scratch / "fundamental_conversion.cpp";
        test_support::write_file(cpp1_path, translated.cpp1);
        const auto compiled = test_support::run_process({compiler, "-std=c++23", "-fsyntax-only",
            "-I", CPPFRONTIER_RUNTIME_INCLUDE, cpp1_path.string()}, scratch,
            std::chrono::seconds{60});
        INFO("compiler output: " << compiled.output);
        REQUIRE_FALSE(compiled.timed_out);
        CHECK(compiled.exit_status != 0);
        CHECK(test_support::first_error_line(compiled.output).find("static_cast") !=
              std::string::npos);
    }
}

TEST_CASE("a deferred local of a reference type the translator cannot see is a static assertion",
          "[runtime][initialization][hunt]") {
    const auto compiler = std::string{CPPFRONTIER_GXX};
    if (compiler.empty()) SKIP("g++ is unavailable");
    const auto scratch = test_support::scratch_dir("cppfrontier-deferred-decltype-reference");
    const auto translated = cppfrontier::translator{}.translate_source(
        "main: () = {\n"
        "    v: std::vector<int> = (1, 2);\n"
        "    x: decltype(v.front());\n"
        "    x = v[1];\n"
        "}\n");
    REQUIRE_FALSE(translated.has_errors());
    const auto cpp1_path = scratch / "deferred_decltype_reference.cpp";
    test_support::write_file(cpp1_path, translated.cpp1);
    const auto compiled = test_support::run_process({compiler, "-std=c++23", "-fsyntax-only",
        "-I", CPPFRONTIER_RUNTIME_INCLUDE, cpp1_path.string()}, scratch,
        std::chrono::seconds{60});
    INFO("compiler output: " << compiled.output);
    REQUIRE_FALSE(compiled.timed_out);
    CHECK(compiled.exit_status != 0);
    CHECK(test_support::first_error_line(compiled.output).find(
              "an object without an initializer cannot have a reference type") !=
          std::string::npos);
}

TEST_CASE("an integer constant as a floating-point type compiles without warnings with each compiler",
          "[runtime][as][hunt]") {
    // Clang warns of a shift by the width of the type where it is not evaluated.
    const auto scratch = test_support::scratch_dir("cppfrontier-as-exact-floating");
    const auto cpp1_path = scratch / "as_exact_floating.cpp";
    test_support::write_file(cpp1_path,
        "#include \"cpp2util.h\"\n"
        "static_assert(cpp2::impl::as_<double, 5>() == 5.0);\n"
        "static_assert(cpp2::impl::as_<long double, 5>() == 5.0L);\n"
        "static_assert(cpp2::impl::as_<float, 16777216LL>() == 16777216.0f);\n"
        "static_assert(cpp2::impl::as_<double, -7>() == -7.0);\n"
        "int main() {}\n");
    for (const auto* compiler : {CPPFRONTIER_GXX, "clang++"}) {
        if (std::string_view{compiler}.empty()) continue;
        const auto compiled = test_support::run_process({compiler, "-std=c++20", "-Wall", "-Wextra",
            "-Werror", "-fsyntax-only", "-I", CPPFRONTIER_RUNTIME_INCLUDE, cpp1_path.string()},
            scratch, std::chrono::seconds{60});
        INFO(compiler << " output: " << compiled.output);
        REQUIRE_FALSE(compiled.timed_out);
        // 127: the compiler is not installed
        CHECK((compiled.exit_status == 0 || compiled.exit_status == 127));
    }
}

TEST_CASE("a variant with a std::monostate alternative converts to text without warnings with each compiler",
          "[runtime][interpolation][hunt]") {
    // The monostate alternative is "(empty)", not a deprecated "(customize me ...)".
    const auto scratch = test_support::scratch_dir("cppfrontier-variant-monostate-text");
    const auto cpp1_path = scratch / "variant_monostate_text.cpp";
    test_support::write_file(cpp1_path,
        "#include \"cpp2util.h\"\n"
        "int main() {\n"
        "    std::variant<std::monostate, int> v;\n"
        "    std::variant<int, std::monostate> w = 5;\n"
        "    return cpp2::to_string(v) == \"(empty)\" && cpp2::to_string(w) == \"5\"\n"
        "        && cpp2::to_string(v, \"{:>8}\") == \" (empty)\" ? 0 : 1;\n"
        "}\n");
    for (const auto* compiler : {CPPFRONTIER_GXX, "clang++"}) {
        if (std::string_view{compiler}.empty()) continue;
        const auto binary = scratch / (std::string{"variant_monostate_text_"} +
                                       (std::string_view{compiler} == "clang++" ? "clang" : "gcc"));
        const auto compiled = test_support::run_process({compiler, "-std=c++23", "-Wall", "-Wextra",
            "-Werror", "-I", CPPFRONTIER_RUNTIME_INCLUDE, cpp1_path.string(), "-o", binary.string()},
            scratch, std::chrono::seconds{120});
        INFO(compiler << " output: " << compiled.output);
        REQUIRE_FALSE(compiled.timed_out);
        // 127: the compiler is not installed
        if (compiled.exit_status == 127) continue;
        REQUIRE(compiled.exit_status == 0);
        const auto ran = test_support::run_process({binary.string()}, scratch, std::chrono::seconds{10});
        CHECK(ran.exit_status == 0);
    }
}

TEST_CASE("a bounds-checked subscript by a bool compiles without warnings with each compiler",
          "[runtime][bounds][hunt]") {
    // GCC warns of comparing a bool with 0 (-Wbool-compare).
    const auto scratch = test_support::scratch_dir("cppfrontier-bounds-bool-index");
    const auto cpp1_path = scratch / "bounds_bool_index.cpp";
    test_support::write_file(cpp1_path,
        "#include \"cpp2util.h\"\n"
        "int main(int argc, char**) {\n"
        "    std::array<int, 2> a{1, 2};\n"
        "    bool b = argc > 0;\n"
        "    return CPP2_ASSERT_IN_BOUNDS(a, b) == 2 ? 0 : 1;\n"
        "}\n");
    for (const auto* compiler : {CPPFRONTIER_GXX, "clang++"}) {
        if (std::string_view{compiler}.empty()) continue;
        const auto compiled = test_support::run_process({compiler, "-std=c++20", "-Wall", "-Wextra",
            "-Werror", "-fsyntax-only", "-I", CPPFRONTIER_RUNTIME_INCLUDE, cpp1_path.string()},
            scratch, std::chrono::seconds{60});
        INFO(compiler << " output: " << compiled.output);
        REQUIRE_FALSE(compiled.timed_out);
        // 127: the compiler is not installed
        CHECK((compiled.exit_status == 0 || compiled.exit_status == 127));
    }
}

TEST_CASE("a sized container indexable by an integer is bounds-checked, iterators or not",
          "[runtime][bounds]") {
    // Not a container with a key_type, nor one that no_subscript_check marks.
    const auto scratch = test_support::scratch_dir("cppfrontier-bounds-sized");
    const auto cpp1_path = scratch / "bounds_sized.cpp";
    test_support::write_file(cpp1_path,
        "#include \"cpp2util.h\"\n"
        "#include <bitset>\n"
        "struct grid { auto size() const -> int { return 3; }\n"
        "              auto operator[](int i) const -> int { return i < 3 ? i : -1; } };\n"
        "struct sparse { auto size() const -> int { return 1; }\n"
        "                auto operator[](int i) const -> int { return i == 5 ? 50 : 0; } };\n"
        "template <> struct cpp2::no_subscript_check<sparse> : std::true_type {};\n"
        "struct keyed { using key_type = int; auto size() const -> int { return 0; }\n"
        "               auto operator[](int k) const -> int { return k * 2; } };\n"
        "void report(CPP2_MESSAGE_PARAM msg CPP2_SOURCE_LOCATION_PARAM) { throw std::out_of_range(msg); }\n"
        "auto traps(auto f) -> bool { try { f(); return false; } catch (std::out_of_range const&) { return true; } }\n"
        "int main(int argc, char**) {\n"
        "    cpp2::bounds_safety.set_handler(report);\n"
        "    std::bitset<8> b; grid g; sparse s; keyed m;\n"
        "    int i = argc + 8;\n"
        "    static_assert(cpp2::impl::bounds_checked<std::bitset<8>> && cpp2::impl::bounds_checked<grid>);\n"
        "    static_assert(!cpp2::impl::bounds_checked<sparse> && !cpp2::impl::bounds_checked<keyed>);\n"
        "    return traps([&] { (void)CPP2_ASSERT_IN_BOUNDS(b, i); })\n"
        "        && traps([&] { (void)CPP2_ASSERT_IN_BOUNDS_LITERAL(g, 3); })\n"
        "        && CPP2_ASSERT_IN_BOUNDS(g, argc) == 1\n"
        "        && CPP2_ASSERT_IN_BOUNDS_LITERAL(s, 5) == 50 && CPP2_ASSERT_IN_BOUNDS(m, i) == 18 ? 0 : 1;\n"
        "}\n");
    for (const auto* compiler : {CPPFRONTIER_GXX, "clang++"}) {
        if (std::string_view{compiler}.empty()) continue;
        const auto binary = scratch / (std::string{"bounds_sized_"} +
                                       (std::string_view{compiler} == "clang++" ? "clang" : "gcc"));
        const auto compiled = test_support::run_process({compiler, "-std=c++20", "-Wall", "-Wextra",
            "-Werror", "-I", CPPFRONTIER_RUNTIME_INCLUDE, cpp1_path.string(), "-o", binary.string()},
            scratch, std::chrono::seconds{120});
        INFO(compiler << " output: " << compiled.output);
        REQUIRE_FALSE(compiled.timed_out);
        // 127: the compiler is not installed
        if (compiled.exit_status == 127) continue;
        REQUIRE(compiled.exit_status == 0);
        const auto ran = test_support::run_process({binary.string()}, scratch, std::chrono::seconds{10});
        CHECK(ran.exit_status == 0);
    }
}

TEST_CASE("a reference that a UFCS call returns binds without warnings with each compiler",
          "[runtime][ufcs][hunt]") {
    // GCC 14 warns of a dangling reference into the ufcs_function temporary
    // (-Wdangling-reference).
    const auto scratch = test_support::scratch_dir("cppfrontier-ufcs-reference-result");
    const auto cpp1_path = scratch / "ufcs_reference_result.cpp";
    test_support::write_file(cpp1_path,
        "#include \"cpp2util.h\"\n"
        "struct holder { std::string s = \"x\"; auto get() const -> std::string const& { return s; } };\n"
        "int main() {\n"
        "    holder h;\n"
        "    auto&& r = CPP2_UFCS(get)(h)();\n"
        "    return r == \"x\" ? 0 : 1;\n"
        "}\n");
    for (const auto* compiler : {CPPFRONTIER_GXX, "clang++"}) {
        if (std::string_view{compiler}.empty()) continue;
        const auto compiled = test_support::run_process({compiler, "-std=c++20", "-Wall", "-Wextra",
            "-Werror", "-fsyntax-only", "-I", CPPFRONTIER_RUNTIME_INCLUDE, cpp1_path.string()},
            scratch, std::chrono::seconds{60});
        INFO(compiler << " output: " << compiled.output);
        REQUIRE_FALSE(compiled.timed_out);
        // 127: the compiler is not installed
        CHECK((compiled.exit_status == 0 || compiled.exit_status == 127));
    }
}
