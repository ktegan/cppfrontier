#include <catch2/catch_all.hpp>
#include "test_support.hpp"

#include <cppfrontier/translator.hpp>

#include "../../src/clang/backend.hpp"

#include <chrono>
#include <filesystem>
#include <string>

#if CPPFRONTIER_POSIX_PROCESS

namespace {

auto translate(const std::string& source, const std::string& path, const std::string& guard = {})
    -> std::string {
    auto options = cppfrontier::translation_options{};
    options.source_path = path;
    options.header_guard = guard;
    const auto result = cppfrontier::translator{}.translate_source(source, options);
    REQUIRE_FALSE(result.has_errors());
    return result.cpp1;
}

auto messages(const cppfrontier::clang_object& object) -> std::string {
    auto text = std::string{};
    for (const auto& value : object.diagnostics) {
        text += value.file + ":" + std::to_string(value.line) + ": " + value.message + "\n";
    }
    return text;
}

auto run(const std::vector<std::string>& arguments, const std::filesystem::path& scratch)
    -> test_support::process_result {
    return test_support::run_process(arguments, scratch, std::chrono::seconds{60});
}

const auto hello = std::string{"main: () = {\n    std::cout << \"Hello, world\\n\";\n}\n"};

}

TEST_CASE("an executable built in process runs, and its line table names the Cpp2 file", "[backend]") {
    const auto scratch = test_support::scratch_dir("cppfrontier-backend");
    const auto session = cppfrontier::clang_session{};
    auto analyzed = false;
    const auto object = cppfrontier::compile_object(
        session, translate(hello, "hello.cpp2"), (scratch / "hello.cpp").string(), {},
        scratch / "hello.o",
        {.debug_info = true, .analyze = [&](clang::ASTContext&, clang::Sema&) { analyzed = true; }});
    INFO(messages(object));
    REQUIRE(object.written);
    CHECK(object.diagnostics.empty());
    CHECK(analyzed);

    const auto executable = scratch / "hello";
    REQUIRE(cppfrontier::link_executable({scratch / "hello.o"}, executable).empty());
    const auto output = run({executable.string()}, scratch);
    CHECK(output.exit_status == 0);
    CHECK(output.output == "Hello, world\n");

    const auto lines = run({CPPFRONTIER_LLVM_DWARFDUMP, "--debug-line", executable.string()}, scratch);
    REQUIRE(lines.exit_status == 0);
    CHECK(lines.output.find("name: \"hello.cpp2\"") != std::string::npos);
}

TEST_CASE("a translated .h2 header replaces its .h file in the compilation", "[backend]") {
    const auto scratch = test_support::scratch_dir("cppfrontier-backend");
    const auto header = (scratch / "square.h2").string();
    const auto square = std::string{"square: (x: int) -> int = x * x;\n"};
    // The translator reads the header; Clang reads only its translation.
    test_support::write_file(header, square);
    const auto object = cppfrontier::compile_object(
        cppfrontier::clang_session{},
        translate("#include \"square.h2\"\nmain: () -> int = square(3) - 9;\n", (scratch / "main.cpp2").string()),
        (scratch / "main.cpp").string(),
        {{(scratch / "square.h").string(), translate(square, header, "SQUARE_H")}},
        scratch / "main.o");
    INFO(messages(object));
    CHECK(object.written);
    CHECK_FALSE(std::filesystem::exists(scratch / "square.h"));
}

TEST_CASE("a Clang error is at its Cpp2 line and writes no object file", "[backend]") {
    const auto scratch = test_support::scratch_dir("cppfrontier-backend");
    auto analyzed = false;
    const auto object = cppfrontier::compile_object(
        cppfrontier::clang_session{}, translate("main: () = {\n    x: int = \"text\";\n}\n", "bad.cpp2"),
        (scratch / "bad.cpp").string(), {}, scratch / "bad.o",
        {.analyze = [&](clang::ASTContext&, clang::Sema&) { analyzed = true; }});
    CHECK_FALSE(object.written);
    CHECK_FALSE(std::filesystem::exists(scratch / "bad.o"));
    REQUIRE(object.diagnostics.size() == 1);
    CHECK(object.diagnostics[0].file == "bad.cpp2");
    CHECK(object.diagnostics[0].line == 2);
    // The analysis reads the AST of a file with errors too.
    CHECK(analyzed);
}

TEST_CASE("the CLI compiles and links Cpp2 files with their headers", "[backend][cli]") {
    const auto scratch = test_support::scratch_dir("cppfrontier-backend");
    std::filesystem::create_directory(scratch / "inc");
    test_support::write_file(scratch / "inc" / "square.h2", "square: (x: int) -> int = x * x;\n");
    test_support::write_file(scratch / "main.cpp2",
                             "#include \"square.h2\"\nauto twice(int x) -> int;\n"
                             "main: () = std::cout << twice(square(3)) << \"\\n\";\n");
    test_support::write_file(scratch / "twice.cpp2", "twice: (x: int) -> int = 2 * x;\n");
    auto result = run({CPPFRONTIER_CLI, "-cwd", scratch.string(), "-I", "inc", "-exe", "program", "main.cpp2", "twice.cpp2"}, scratch);
    INFO(result.output);
    REQUIRE(result.exit_status == 0);
    CHECK_FALSE(std::filesystem::exists(scratch / "main.cpp"));
    CHECK(run({(scratch / "program").string()}, scratch).output == "18\n");

    result = run({CPPFRONTIER_CLI, "-cwd", scratch.string(), "-c", "twice.cpp2"}, scratch);
    CHECK(result.exit_status == 0);
    CHECK(std::filesystem::exists(scratch / "twice.o"));

    // Clang's error, on its Cpp2 token, fails the compilation and removes the old executable.
    test_support::write_file(scratch / "twice.cpp2", "twice: (x: int) -> int = 2 * x;\nbad: int = \"text\";\n");
    result = run({CPPFRONTIER_CLI, "-cwd", scratch.string(), "-I", "inc", "-exe", "program", "main.cpp2", "twice.cpp2"}, scratch);
    CHECK(result.exit_status == 1);
    CHECK(result.output.find("twice.cpp2(2,12): error: cannot initialize") != std::string::npos);
    CHECK_FALSE(std::filesystem::exists(scratch / "program"));
}

#endif
