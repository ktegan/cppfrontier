#include <catch2/catch_all.hpp>
#include "test_support.hpp"

#include <cppfrontier/translator.hpp>

#include "../../src/clang/compile.hpp"
#include "../../src/clang/session.hpp"

#include <algorithm>
#include <chrono>
#include <string>

namespace {

auto translate(const std::string& source,
               cppfrontier::standard_library_mode library = cppfrontier::standard_library_mode::inferred)
    -> std::string {
    auto options = cppfrontier::translation_options{};
    options.source_path = "hello.cpp2";
    options.standard_library = library;
    const auto result = cppfrontier::translator{}.translate_source(source, options);
    REQUIRE_FALSE(result.has_errors());
    return result.cpp1;
}

auto messages(const cppfrontier::clang_unit& unit) -> std::string {
    auto text = std::string{};
    for (const auto& value : unit.diagnostics()) {
        text += value.file + ":" + std::to_string(value.line) + ": " + value.message + "\n";
    }
    return text;
}

const auto hello = std::string{"main: () = {\n    std::cout << \"Hello, world\\n\";\n}\n"};

}

TEST_CASE("a translated hello world parses with no errors in under half a second", "[clang-session]") {
    const auto cpp1 = translate(hello);
    const auto session = cppfrontier::clang_session{};
    // The fastest of three parses, so that a loaded machine does not fail the test.
    auto fastest = std::chrono::duration<double>::max();
    for (auto round = 0; round < 3; ++round) {
        const auto start = std::chrono::steady_clock::now();
        const auto unit = session.parse(cpp1, "hello.cpp");
        fastest = std::min<std::chrono::duration<double>>(fastest, std::chrono::steady_clock::now() - start);
        INFO(messages(unit));
        REQUIRE(unit.ast() != nullptr);
        CHECK(unit.error_count() == 0);
    }
    CHECK(fastest.count() < 0.5);
}

TEST_CASE("each precompiled runtime matches its session's arguments", "[clang-session]") {
    using cppfrontier::standard_library_mode;
    for (const auto* standard : {"c++20", "c++23", "c++2c"}) {
        for (const auto library : {standard_library_mode::inferred, standard_library_mode::include_all,
                                   standard_library_mode::import_all}) {
            const auto session = cppfrontier::clang_session{{.standard = standard, .standard_library = library}};
            const auto unit = session.parse(translate(hello, library), "hello.cpp");
            INFO(session.pch_path().string() << "\n" << messages(unit));
            REQUIRE(unit.ast() != nullptr);
            CHECK(unit.diagnostics().empty());
        }
    }
}

TEST_CASE("Clang's errors are at their Cpp2 line and are not limited in number", "[clang-session]") {
    const auto session = cppfrontier::clang_session{};
    const auto unit = session.parse(translate("main: () = {\n    x: int = \"text\";\n}\n"), "hello.cpp");
    INFO(messages(unit));
    REQUIRE(unit.error_count() == 1);
    CHECK(unit.diagnostics()[0].file == "hello.cpp2");
    CHECK(unit.diagnostics()[0].line == 2);

    auto many = std::string{};
    for (auto index = 0; index < 30; ++index) {
        many += "int f" + std::to_string(index) + " = \"text\";\n";
    }
    CHECK(session.parse(many, "many.cpp").error_count() == 30);
}

#if CPPFRONTIER_POSIX_PROCESS
TEST_CASE("a precompiled runtime survives a touched input file, and a changed one names the rebuild",
          "[clang-session]") {
    const auto scratch = test_support::scratch_dir("cppfrontier-pch");
    const auto runtime = scratch / "runtime";
    const auto precompiled = scratch / "build" / "clang-pch";
    std::filesystem::create_directories(runtime);
    std::filesystem::create_directories(precompiled / "c++23");
    const auto header = runtime / "cpp2util.h";
    // An include guard, as cpp2util.h's, which the precompiled header defines.
    test_support::write_file(header, "#ifndef ANSWER\n#define ANSWER\ninline int answer() { return 42; }\n#endif\n");
    // As CMakeLists.txt precompiles the runtime.
    const auto built = test_support::run_process(
        {CPPFRONTIER_CLANG_EXECUTABLE, "-std=c++23", "-fpch-instantiate-templates", "-Xclang",
         "-fvalidate-ast-input-files-content", "-x", "c++-header", header.string(), "-o",
         (precompiled / "c++23" / "cpp2util.pch").string()},
        scratch, std::chrono::seconds{60});
    INFO(built.output);
    REQUIRE(built.exit_status == 0);

    const auto session = cppfrontier::clang_session{
        {.standard = "c++23", .runtime_directory = runtime, .pch_directory = precompiled}};
    const auto code = std::string{"#include \"cpp2util.h\"\nint x = answer();\n"};
    auto unit = cppfrontier::lowered_unit{};
    unit.main.text = code;
    const auto compile = [&] { return cppfrontier::compile_lowered(session, unit, (scratch / "x.cpp").string()); };
    CHECK(compile().compiled);

    const auto written = std::filesystem::last_write_time(header);
    std::filesystem::last_write_time(header, written + std::chrono::hours{1});
    const auto touched = compile();
    CHECK(touched.compiled);
    CHECK(touched.elsewhere.empty());

    test_support::write_file(header, "#ifndef ANSWER\n#define ANSWER\ninline int answer() { return 43; }\n#endif\n");
    // Clang reads modification times in seconds, and the test may still be in the first one.
    std::filesystem::last_write_time(header, written + std::chrono::hours{2});
    const auto changed = compile();
    CHECK_FALSE(changed.compiled);
    REQUIRE(changed.elsewhere.size() == 1);
    const auto& message = changed.elsewhere.front().message;
    INFO(message);
    CHECK(message.find("has been modified since the precompiled header") != std::string::npos);
    CHECK(message.find("rebuild the precompiled runtime with 'cmake --build " + (scratch / "build").string() + "'") !=
          std::string::npos);
}
#endif
