#include <catch2/catch_all.hpp>
#include "test_support.hpp"

#include <cppfrontier/token.hpp>

#include <algorithm>
#include <cctype>
#include <chrono>
#include <filesystem>
#include <string>

#if CPPFRONTIER_POSIX_PROCESS

namespace {

auto run_cli(const std::filesystem::path& scratch, std::vector<std::string> arguments)
    -> test_support::process_result {
    arguments.insert(arguments.begin(), CPPFRONTIER_CLI);
    return test_support::run_process(arguments, scratch, std::chrono::seconds{10});
}

// The opening of the guard of the `.h2` input at `path` with `text`, whose
// file name is spelled `name` in the guard.
auto guard_opening(std::string_view name, std::string_view path, std::string_view text)
    -> std::string {
    auto guard = std::string{name} + "_";
    for (const auto value : cppfrontier::file_hash(path, text)) {
        guard += static_cast<char>(std::toupper(static_cast<unsigned char>(value)));
    }
    guard += "_CPP2";
    return "#ifndef " + guard + "\n#define " + guard + "\n";
}

}

TEST_CASE("CLI rejects malformed worker counts", "[cli]") {
    const auto scratch = test_support::scratch_dir("cppfrontier-cli");
    const auto input = scratch / "input.cpp2";
    test_support::write_file(input, "main: () -> int = { return 0; }\n");

    for (const auto& value : {"2x", "-1", "0"}) {
        CAPTURE(value);
        const auto result = run_cli(scratch, {"-j", value, input.string()});
        CHECK(result.exit_status == 1);
        CHECK(result.output.find("-j requires a positive integer") != std::string::npos);
    }
}

TEST_CASE("CLI reports a worker count out of range", "[cli][hunt]") {
    const auto scratch = test_support::scratch_dir("cppfrontier-cli");
    const auto input = scratch / "input.cpp2";
    test_support::write_file(input, "main: () -> int = { return 0; }\n");

    const auto result = run_cli(scratch, {"-j", "99999999999", input.string()});
    CHECK(result.exit_status == 1);
    CHECK(result.output.find("-j 99999999999 is out of range") != std::string::npos);
}

TEST_CASE("CLI rejects output paths that refer to the input file", "[cli]") {
    const auto scratch = test_support::scratch_dir("cppfrontier-cli");
    const auto input = scratch / "input.cpp2";
    const auto source = std::string{"main: () -> int = { return 0; }\n"};
    test_support::write_file(input, source);

    const auto result = run_cli(scratch, {input.string(), "-o", input.string()});
    CHECK(result.exit_status == 1);
    CHECK(result.output.find("is the input file") != std::string::npos);
    CHECK(test_support::read_file(input) == source);
}

TEST_CASE("CLI writes the default output in the current directory", "[cli]") {
    const auto scratch = test_support::scratch_dir("cppfrontier-cli");
    const auto sources = scratch / "sources";
    std::filesystem::create_directory(sources);
    test_support::write_file(sources / "input.cpp2", "main: () -> int = { return 0; }\n");
    test_support::write_file(sources / "lib.h2", "f: () -> int = 1;\n");
    test_support::write_file(sources / "input", "main: () -> int = { return 0; }\n");

    const auto result = run_cli(scratch, {"-cwd", scratch.string(),
        "sources/input.cpp2", "sources/lib.h2"});
    CHECK(result.exit_status == 0);
    CHECK(result.output == "sources/input.cpp2... ok (all Cpp2, passes safety checks)\n\n"
                           "sources/lib.h2... ok (all Cpp2, passes safety checks)\n\n");
    CHECK_FALSE(test_support::read_file(scratch / "input.cpp").empty());
    const auto header = test_support::read_file(scratch / "lib.h");
    CHECK(header.starts_with(
        guard_opening("LIB_2EH2", "sources/lib.h2", "f: () -> int = 1;\n")));
    CHECK(header.ends_with("#endif\n"));

    test_support::write_file(sources / "3d.h2", "f: () -> int = 1;\n");
    CHECK(run_cli(scratch, {"-cwd", scratch.string(), "sources/3d.h2"}).exit_status == 0);
    CHECK(test_support::read_file(scratch / "3d.h").starts_with(
        guard_opening("_33D_2EH2", "sources/3d.h2", "f: () -> int = 1;\n")));

    const auto rejected = run_cli(scratch, {"-cwd", sources.string(), "input"});
    CHECK(rejected.exit_status == 1);
    CHECK(rejected.output.find("error: source filename must end with .cpp2 or .h2") !=
          std::string::npos);
}

TEST_CASE("CLI gives a .h2 input a distinct header guard for every output name", "[cli][hunt]") {
    const auto scratch = test_support::scratch_dir("cppfrontier-cli");
    test_support::write_file(scratch / "a-b.h2", "f: () -> int = 1;\n");
    test_support::write_file(scratch / "a_b.h2", "g: () -> int = 2;\n");
    CHECK(run_cli(scratch, {"-cwd", scratch.string(), "a-b.h2", "a_b.h2"}).exit_status ==
          0);
    const auto a_b = guard_opening("A_2DB_2EH2", "a-b.h2", "f: () -> int = 1;\n");
    CHECK(test_support::read_file(scratch / "a-b.h").starts_with(a_b));
    CHECK(test_support::read_file(scratch / "a_b.h").starts_with(
        guard_opening("A_5FB_2EH2", "a_b.h2", "g: () -> int = 2;\n")));
    // An output not named `x.h` is a header too, with inline definitions.
    CHECK(run_cli(scratch, {"-cwd", scratch.string(), "a-b.h2", "-o", "x.hpp"})
              .exit_status == 0);
    const auto header = test_support::read_file(scratch / "x.hpp");
    CHECK(header.starts_with(a_b));
    CHECK(header.find("inline auto f()") != std::string::npos);
    // One name in two directories, also with one text, has two guards.
    for (const auto* directory : {"d1", "d2"}) {
        std::filesystem::create_directory(scratch / directory);
        test_support::write_file(scratch / directory / "x.h2", "f: () -> int = 1;\n");
        CHECK(run_cli(scratch, {"-cwd", scratch.string(), std::string{directory} + "/x.h2",
                                "-o", std::string{directory} + "/x.h"}).exit_status == 0);
        CHECK(test_support::read_file(scratch / directory / "x.h").starts_with(
            guard_opening("X_2EH2", std::string{directory} + "/x.h2", "f: () -> int = 1;\n")));
    }
    CHECK(guard_opening("X_2EH2", "d1/x.h2", "") != guard_opening("X_2EH2", "d2/x.h2", ""));
}

TEST_CASE("CLI rejects a directory as its input", "[cli][hunt]") {
    const auto scratch = test_support::scratch_dir("cppfrontier-cli");
    std::filesystem::create_directory(scratch / "dir.cpp2");
    const auto result = run_cli(scratch, {"-cwd", scratch.string(), "dir.cpp2"});
    CHECK(result.exit_status == 1);
    CHECK(result.output.find("dir.cpp2: error: input is a directory: dir.cpp2") != std::string::npos);
    CHECK_FALSE(std::filesystem::exists(scratch / "dir.cpp"));
}

TEST_CASE("CLI removes the output of an earlier translation when one fails", "[cli][hunt]") {
    const auto scratch = test_support::scratch_dir("cppfrontier-cli");
    const auto directory = scratch.string();
    test_support::write_file(scratch / "x.cpp2", "main: () -> int = 1;\n");
    CHECK(run_cli(scratch, {"-cwd", directory, "x.cpp2", "-source-map", "x.map", "-MF", "x.d"})
              .exit_status == 0);
    CHECK(std::filesystem::exists(scratch / "x.cpp"));
    CHECK(std::filesystem::exists(scratch / "x.map"));
    CHECK(std::filesystem::exists(scratch / "x.d"));
    // The source map and dependency file are removed with the output.
    test_support::write_file(scratch / "x.cpp2", "main: () = { x := ; }\n");
    CHECK(run_cli(scratch, {"-cwd", directory, "x.cpp2", "-source-map", "x.map", "-MF", "x.d"})
              .exit_status == 1);
    CHECK_FALSE(std::filesystem::exists(scratch / "x.cpp"));
    CHECK_FALSE(std::filesystem::exists(scratch / "x.map"));
    CHECK_FALSE(std::filesystem::exists(scratch / "x.d"));
    // A missing input, or an output that is the input, removes nothing.
    test_support::write_file(scratch / "y.cpp", "int y;\n");
    CHECK(run_cli(scratch, {"-cwd", directory, "y.cpp2"}).exit_status == 1);
    CHECK(std::filesystem::exists(scratch / "y.cpp"));
    CHECK(run_cli(scratch, {"-cwd", directory, "x.cpp2", "-o", "x.cpp2"}).exit_status == 1);
    CHECK(std::filesystem::exists(scratch / "x.cpp2"));
}

TEST_CASE("CLI rejects two inputs with the same output path", "[cli][review]") {
    const auto scratch = test_support::scratch_dir("cppfrontier-cli");
    for (const auto* directory : {"1", "2"}) {
        std::filesystem::create_directory(scratch / ("d" + std::string{directory}));
        test_support::write_file(scratch / ("d" + std::string{directory}) / "x.cpp2",
                                 std::string{"main: () -> int = "} + directory + ";\n");
    }
    const auto result = run_cli(scratch, {"-cwd", scratch.string(), "d1/x.cpp2", "d2/x.cpp2"});
    CHECK(result.exit_status == 1);
    CHECK(result.output.find("d1/x.cpp2... ok") != std::string::npos);
    CHECK(result.output.find("d2/x.cpp2: error: output path x.cpp is also the output of d1/x.cpp2") !=
          std::string::npos);
    CHECK(test_support::read_file(scratch / "x.cpp").find("return 1;") != std::string::npos);
}

TEST_CASE("CLI rejects unknown and ambiguous flags as upstream", "[cli]") {
    const auto scratch = test_support::scratch_dir("cppfrontier-cli");
    const auto unknown = run_cli(scratch, {"--bad-option", "x.cpp2"});
    CHECK(unknown.exit_status == 1);
    CHECK(unknown.output == "--bad-option - unknown compiler flag name (try -help)\n");

    const auto ambiguous = run_cli(scratch, {"-ver", "x.cpp2"});
    CHECK(ambiguous.exit_status == 1);
    CHECK(ambiguous.output == "-ver - ambiguous compiler flag name, did you mean one of these?\n"
                              "  -vers[ion]\n  -verb[ose]\n");

    const auto lone = run_cli(scratch, {"-", "x.cpp2"});
    CHECK(lone.exit_status == 1);
    CHECK(lone.output == "- - missing compiler flag name (try -help)\n");

    for (const auto* removed : {"-debug", "-_debug", "-_gen_build", "--help", "--out"}) {
        CAPTURE(removed);
        const auto rejected = run_cli(scratch, {removed, "x.cpp2"});
        CHECK(rejected.exit_status == 1);
        CHECK(rejected.output == std::string{removed} + " - unknown compiler flag name (try -help)\n");
    }

    const auto missing = run_cli(scratch, {"x.cpp2", "-o"});
    CHECK(missing.exit_status == 1);
    CHECK(missing.output.find("missing argument to option -o") != std::string::npos);

    CHECK(run_cli(scratch, {}).exit_status == 1);
    CHECK(run_cli(scratch, {"-vers"}).exit_status == 0);
    CHECK(run_cli(scratch, {"-?"}).output.find("-o[utput] filename") != std::string::npos);
}

TEST_CASE("CLI reports diagnostics in upstream's formats", "[cli]") {
    const auto scratch = test_support::scratch_dir("cppfrontier-cli");
    const auto input = scratch / "bad.cpp2";
    test_support::write_file(input, "main: () = {\n    x := ;\n}\n");
    const auto name = input.string();

    const auto result = run_cli(scratch, {name, "-o", (scratch / "bad.cpp").string()});
    CHECK(result.exit_status == 1);
    CHECK(result.output.starts_with(name + "...\n" + name + "(2,"));
    CHECK(result.output.find("): error: ") != std::string::npos);
    CHECK(result.output.ends_with("\n\n"));

    const auto colon = run_cli(scratch, {"-fo", "-q", name, "-o",
        (scratch / "bad.cpp").string()});
    CHECK(colon.output.starts_with("\n" + name + ":2:"));
}

TEST_CASE("CLI writes the Cpp1 only when Clang's check finds no error, unless -translate-only",
          "[cli][clang]") {
    const auto scratch = test_support::scratch_dir("cppfrontier-cli");
    const auto input = scratch / "typed.cpp2";
    const auto output = scratch / "typed.cpp";
    test_support::write_file(input, "main: () = {\n    x: int = \"text\";\n}\n");
    const auto name = input.string();

    // An earlier output is removed, as after the translator's own errors.
    test_support::write_file(output, "stale");
    const auto checked = run_cli(scratch, {name, "-o", output.string()});
    CHECK(checked.exit_status == 1);
    CHECK(checked.output.find(name + "(2,14): error: ") != std::string::npos);
    CHECK_FALSE(std::filesystem::exists(output));

    const auto translated = run_cli(scratch, {"-translate-only", name, "-o", output.string()});
    CHECK(translated.exit_status == 0);
    CHECK(test_support::read_file(output).find("int x {\"text\"};") != std::string::npos);

    // Several files are checked on the workers, each by its own Clang instance.
    for (const auto* file : {"a.cpp2", "b.cpp2", "c.cpp2"}) {
        test_support::write_file(scratch / file, "f: (x: int) -> int = x + 1;\n");
    }
    const auto files = run_cli(scratch, {"-cwd", scratch.string(), "-j", "3", "a.cpp2", "b.cpp2", "c.cpp2"});
    CHECK(files.exit_status == 0);
    CHECK(std::filesystem::exists(scratch / "c.cpp"));

    const auto combined = run_cli(scratch, {"-translate-only", "-c", name});
    CHECK(combined.exit_status == 1);
    CHECK(combined.output.find("-translate-only cannot be combined with -c or -exe") != std::string::npos);
}

TEST_CASE("CLI runs the typed checks on an included header's code", "[cli][clang][headers]") {
    const auto scratch = test_support::scratch_dir("cppfrontier-cli");
    test_support::write_file(scratch / "lib.h2", "count: () -> std::size_t = {\n    s: std::string = \"a\";\n"
                                                 "    v: std::string_view = s + \"b\";\n    return v.size();\n}\n");
    test_support::write_file(scratch / "use.cpp2", "#include \"lib.h2\"\nmain: () = { _ = count(); }\n");
    const auto result = run_cli(scratch, {"-cwd", scratch.string(), "use.cpp2"});
    CHECK(result.exit_status == 1);
    CHECK(result.output.find("lib.h2(3,27): error: this expression makes a temporary") != std::string::npos);
    CHECK(result.output.find("use.cpp2(") == std::string::npos);
}

TEST_CASE("CLI follows a Cpp2 callee of an included header into what its result refers into",
          "[cli][clang][headers][dangling-view]") {
    const auto scratch = test_support::scratch_dir("cppfrontier-cli");
    test_support::write_file(scratch / "lib.h2",
                             "mks: () -> std::string = \"a string long enough to live on the heap\";\n"
                             "word: (s: std::string) -> std::string_view = s;\n"
                             "view_of: (x) -> std::string_view = x;\n"
                             "holder: type = {\n"
                             "    s: std::string = \"a string long enough to live on the heap\";\n"
                             "    operator=: (out this) = { }\n"
                             "    label: (this) -> std::string_view = s;\n"
                             "}\n");
    const auto check = [&](const std::string& statements) {
        test_support::write_file(scratch / "use.cpp2",
                                 "#include \"lib.h2\"\nmkview: () -> std::string_view = \"x\";\n"
                                 "main: () = {\n    s := mks();\n    h: holder = ();\n" + statements + "}\n");
        return run_cli(scratch, {"-cwd", scratch.string(), "use.cpp2"});
    };
    const auto dangles = [](const test_support::process_result& result, std::string_view at, std::string_view type) {
        INFO(result.output);
        CHECK(result.exit_status == 1);
        CHECK(result.output.find("use.cpp2" + std::string{at} + ": error: this expression makes a temporary " +
                                 std::string{type}) != std::string::npos);
    };
    SECTION("a view of a parameter's temporary argument") {
        dangles(check("    v: std::string_view = word(mks());\n    std::cout << v;\n"), "(6,32)", "std::string");
    }
    SECTION("a view of a parameter's lvalue argument") {
        const auto result = check("    v: std::string_view = word(s);\n    std::cout << v;\n");
        INFO(result.output);
        CHECK(result.exit_status == 0);
    }
    SECTION("a member function's view of its temporary object") {
        dangles(check("    v: std::string_view = holder().label();\n    std::cout << v;\n"), "(6,27)", "holder");
        const auto lvalue = check("    v: std::string_view = h.label();\n    std::cout << v;\n");
        INFO(lvalue.output);
        CHECK(lvalue.exit_status == 0);
    }
    SECTION("a template, in each instantiation") {
        dangles(check("    v: std::string_view = view_of(mks());\n    std::cout << v;\n"), "(6,35)", "std::string");
        const auto copied = check("    v: std::string_view = view_of(mkview());\n    std::cout << v;\n");
        INFO(copied.output);
        CHECK(copied.exit_status == 0);
    }
}

TEST_CASE("CLI reports Clang's errors in Cpp1 lines that name a token or bind nothing", "[cli][clang]") {
    const auto scratch = test_support::scratch_dir("cppfrontier-cli");
    // `expected ')'` names a token kind; a structured binding of an int has bindings without a type.
    test_support::write_file(scratch / "token.cpp2", "int f(int x;\nmain: () = { }\n");
    test_support::write_file(scratch / "binding.cpp2",
                             "main: () = { }\nauto g() -> void { const auto [a, b] = 3; }\n");
    const auto token = run_cli(scratch, {"-cwd", scratch.string(), "token.cpp2"});
    INFO(token.output);
    CHECK(token.exit_status == 1);
    CHECK(token.output.find(":1:12: error: expected ')'") != std::string::npos);
    const auto binding = run_cli(scratch, {"-cwd", scratch.string(), "binding.cpp2"});
    INFO(binding.output);
    CHECK(binding.exit_status == 1);
    CHECK(binding.output.find("binding.cpp2(2,31): error: cannot decompose") != std::string::npos);
}

TEST_CASE("CLI rejects the pointer arithmetic of args.argv and of a Cpp1 call's result", "[cli][clang][pointers]") {
    const auto scratch = test_support::scratch_dir("cppfrontier-cli");
    test_support::write_file(scratch / "argv.cpp2",
                             "main: (args) = {\n    name: std::string = args.argv[0];\n    std::cout << name;\n}\n");
    const auto argv = run_cli(scratch, {"-cwd", scratch.string(), "argv.cpp2"});
    INFO(argv.output);
    CHECK(argv.exit_status == 1);
    CHECK(argv.output.find("argv.cpp2(2,34): error: [ - 'args.argv' is a pointer") != std::string::npos);

    test_support::write_file(scratch / "other.cpp2",
                             "main: (args) = {\n    p := args.argv;\n    std::cout << p[0];\n}\n");
    const auto other = run_cli(scratch, {"-cwd", scratch.string(), "other.cpp2"});
    INFO(other.output);
    CHECK(other.exit_status == 1);
    CHECK(other.output.find("other.cpp2(3,19): error: [ - pointer arithmetic is illegal") != std::string::npos);

    test_support::write_file(scratch / "call.cpp2",
                             "f: (p: *int) -> *int = p;\nmain: () = {\n    s: std::string = \"ab\";\n    x := 1;\n"
                             "    _ = s.data() + 1;\n    _ = f(x&) + 1;\n}\n");
    const auto call = run_cli(scratch, {"-cwd", scratch.string(), "call.cpp2"});
    INFO(call.output);
    CHECK(call.exit_status == 1);
    CHECK(call.output.find("call.cpp2(5,18): error: + - offsetting the pointer that a function declared in Cpp1") !=
          std::string::npos);
    CHECK(call.output.find("std::span(s).subspan(n)") != std::string::npos);
    CHECK(call.output.find("call.cpp2(6,15): error: + - pointer arithmetic is illegal") != std::string::npos);
}

TEST_CASE("CLI accepts arithmetic on a class's iterator that the library makes a pointer", "[cli][clang][pointers]") {
    const auto scratch = test_support::scratch_dir("cppfrontier-cli");
    test_support::write_file(scratch / "iterator.cpp2",
                             "#include <array>\n"
                             "main: () -> int = {\n"
                             "    a: std::array<int, 3> = (1, 2, 3);\n"
                             "    it := a.begin();\n"
                             "    it++;\n"
                             "    c: std::array<int, 3>::const_iterator = a.cbegin() + 1;\n"
                             "    c += 1;\n"
                             "    p := a.data();\n"
                             "    p++;\n"
                             "    return it* + c* + p*;\n"
                             "}\n");
    const auto run = run_cli(scratch, {"-cwd", scratch.string(), "iterator.cpp2"});
    INFO(run.output);
    CHECK(run.exit_status == 1);
    CHECK(run.output.find("iterator.cpp2(9,6): error: ++ - pointer arithmetic is illegal") != std::string::npos);
    CHECK(run.output.find("error", run.output.find("error") + 1) == std::string::npos);
}

TEST_CASE("CLI compares a constant declared as a non-negative literal with either signedness",
          "[cli][clang][comparisons]") {
    const auto scratch = test_support::scratch_dir("cppfrontier-cli");
    test_support::write_file(scratch / "constant.cpp2",
                             "N: i32 == 10;\nM: i32 == -1;\n"
                             "f: (u: u32) -> bool = u == N || u == M || u < N || u < M;\nmain: () = { }\n");
    const auto result = run_cli(scratch, {"-cwd", scratch.string(), "constant.cpp2"});
    INFO(result.output);
    CHECK(result.exit_status == 1);
    CHECK(result.output.find("'u == N'") == std::string::npos);
    CHECK(result.output.find("'u < N'") == std::string::npos);
    CHECK(result.output.find("constant.cpp2(3,33): error: 'u == M' is a mixed signed/unsigned") != std::string::npos);
    CHECK(result.output.find("constant.cpp2(3,52): error: 'u < M' is a mixed signed/unsigned") != std::string::npos);
}

TEST_CASE("CLI reports a mixed-sign comparison in an @autodiff function once", "[cli][clang][comparisons]") {
    const auto scratch = test_support::scratch_dir("cppfrontier-cli");
    test_support::write_file(scratch / "derived.cpp2",
                             "ad: @autodiff type = {\n"
                             "    f: (x: double, u: u32, i: i32) -> double = {\n"
                             "        if u < i { return x; }\n"
                             "        return x * x;\n"
                             "    }\n"
                             "}\n"
                             "main: () = { _ = ad::f(1.0, 2, 3); }\n");
    const auto result = run_cli(scratch, {"-cwd", scratch.string(), "derived.cpp2"});
    INFO(result.output);
    CHECK(result.exit_status == 1);
    const auto first = result.output.find("error: ");
    CHECK(result.output.find("derived.cpp2(3,12): error: 'u < i' is a mixed signed/unsigned") != std::string::npos);
    CHECK(result.output.find("error: ", first + 1) == std::string::npos);
}

TEST_CASE("CLI -O sets the optimization level of -c and -exe", "[cli][backend]") {
    const auto scratch = test_support::scratch_dir("cppfrontier-cli");
    test_support::write_file(scratch / "sum.cpp2",
                             "twice: <T> (x: T) -> T = x + x;\n"
                             "main: () = {\n    s := 0;\n    for (1, 2, 3) do (e) { s += twice(e); }\n"
                             "    std::cout << s << \"\\n\";\n}\n");
    const auto compile = [&](const std::string& level, const std::string& object) {
        auto arguments = std::vector<std::string>{"-cwd", scratch.string(), "-c", "sum.cpp2", "-o", object};
        if (!level.empty()) arguments.push_back(level);
        const auto result = run_cli(scratch, arguments);
        INFO(result.output);
        CHECK(result.exit_status == 0);
        return test_support::read_file(scratch / object);
    };
    const auto plain = compile("", "plain.o");
    CHECK(compile("-O0", "o0.o") == plain);
    CHECK(compile("-O2", "o2.o") != plain);
    CHECK(compile("-Os", "os.o") != plain);

    const auto linked = run_cli(scratch, {"-cwd", scratch.string(), "-O3", "-exe", "sum", "sum.cpp2"});
    INFO(linked.output);
    REQUIRE(linked.exit_status == 0);
    CHECK(test_support::run_process({(scratch / "sum").string()}, scratch, std::chrono::seconds{10})
              .output == "12\n");

    const auto unknown = run_cli(scratch, {"-O4", "-c", "sum.cpp2"});
    CHECK(unknown.exit_status == 1);
    CHECK(unknown.output.find("unsupported optimization level '-O4'") != std::string::npos);
}

TEST_CASE("CLI -library-hardening defines the standard library's hardening macros for -exe",
          "[cli][backend]") {
    const auto scratch = test_support::scratch_dir("cppfrontier-cli");
    test_support::write_file(scratch / "mode.cpp2",
                             "#ifdef _LIBCPP_HARDENING_MODE\nconstexpr auto hardened = true;\n#else\n"
                             "constexpr auto hardened = false;\n#endif\n"
                             "main: () = std::cout << hardened << \"\\n\";\n");
    const auto mode = [&](std::vector<std::string> flags) {
        flags.insert(flags.end(), {"-cwd", scratch.string(), "-O2", "-exe", "mode", "mode.cpp2"});
        const auto result = run_cli(scratch, flags);
        INFO(result.output);
        REQUIRE(result.exit_status == 0);
        return test_support::run_process({(scratch / "mode").string()}, scratch, std::chrono::seconds{10}).output;
    };
    CHECK(mode({}) == "0\n");
    CHECK(mode({"-library-hardening"}) == "1\n");
}

TEST_CASE("CLI checks a conversion to an unfixed enumeration against its enumerators' range",
          "[cli][backend][checked-arithmetic]") {
    const auto scratch = test_support::scratch_dir("cppfrontier-cli");
    test_support::write_file(scratch / "color.cpp2",
                             "enum color { red, green, blue };\n"
                             "main: (args) -> int = {\n"
                             "    c := color(args.ssize() + 2);\n"
                             "    std::cout << c;\n"
                             "    return 0;\n"
                             "}\n");
    const auto built = run_cli(scratch, {"-cwd", scratch.string(), "-checked-arithmetic", "-exe", "color",
                                         "color.cpp2"});
    INFO(built.output);
    REQUIRE(built.exit_status == 0);
    // 3 is a value of `color`, as of a 2-bit bit-field; 4 is not.
    const auto in_range = test_support::run_process({(scratch / "color").string()}, scratch, std::chrono::seconds{10});
    CHECK(in_range.exit_status == 0);
    CHECK(in_range.output == "3");
    const auto out = test_support::run_process({(scratch / "color").string(), "-"}, scratch, std::chrono::seconds{10});
    CHECK(out.exit_status != 0);
    CHECK(out.output.find("conversion to an enumeration out of range") != std::string::npos);
}

TEST_CASE("CLI -checked-arithmetic checks arithmetic, which no experiment enables", "[cli][checked-arithmetic]") {
    const auto scratch = test_support::scratch_dir("cppfrontier-cli");
    test_support::write_file(scratch / "add.cpp2", "f: (a: int, b: int) -> int = a + b;\n");
    for (const auto* flag : {"-checked-arithmetic", "-experiment=all", ""}) {
        CAPTURE(flag);
        auto arguments = std::vector<std::string>{"-cwd", scratch.string(), "-translate-only", "add.cpp2"};
        if (*flag != '\0') arguments.insert(arguments.begin() + 2, flag);
        const auto run = run_cli(scratch, arguments);
        INFO(run.output);
        REQUIRE(run.exit_status == 0);
        const auto cpp1 = test_support::read_file(scratch / "add.cpp");
        CHECK((cpp1.find("cpp2::checked_add(a, b)") != std::string::npos) == (std::string_view{flag} == "-checked-arithmetic"));
    }
    for (const auto* name : {"checked-arithmetic", "invalidated-view", "escaping-store", "use-after-move", "upstream-warnings", "next-list", "unsafe"}) {
        CAPTURE(name);
        const auto run = run_cli(scratch, {"-cwd", scratch.string(), "-translate-only",
                                           "-experiment=" + std::string{name}, "add.cpp2"});
        CHECK(run.exit_status == 1);
        CHECK(run.output.find("unknown experiment") != std::string::npos);
    }
}

TEST_CASE("CLI prints warnings after the status line and succeeds", "[cli]") {
    const auto scratch = test_support::scratch_dir("cppfrontier-cli");
    const auto input = scratch / "warn.cpp2";
    const auto output = (scratch / "warn.cpp").string();
    test_support::write_file(input,
        "P: type = { public name: std::string = (); }\n"
        "f: (move p: P) = { x := p.name; y := p.name; }\n");
    const auto name = input.string();
    const auto warning = name + "(2,20): warning: 'p.name' is copied, not moved";

    const auto result = run_cli(scratch, {name, "-o", output});
    CHECK(result.exit_status == 0);
    CHECK(result.output.starts_with(name + "... ok (all Cpp2, passes safety checks)\n" + warning));
    CHECK(result.output.ends_with("to move it\n\n"));
    CHECK_FALSE(test_support::read_file(output).empty());

    const auto pure = run_cli(scratch, {"-p", "-q", name, "-o", output});
    CHECK(pure.exit_status == 0);
    CHECK(pure.output.starts_with(warning));
}

TEST_CASE("CLI applies upstream's output flags", "[cli][options]") {
    const auto scratch = test_support::scratch_dir("cppfrontier-cli");
    const auto input = scratch / "input.cpp2";
    const auto output = scratch / "output.cpp";
    test_support::write_file(input, "f: (a: int, b: int, c: int) -> bool = a < b <= c;\n");
    const auto translate = [&](std::vector<std::string> flags) {
        flags.insert(flags.end(), {"-q", input.string(), "-o", output.string()});
        const auto result = run_cli(scratch, flags);
        CHECK(result.exit_status == 0);
        CHECK(result.output.empty());
        return test_support::read_file(output);
    };

    const auto plain = translate({});
    CHECK(plain.find("#line 1 \"" + input.string() + "\"") != std::string::npos);
    CHECK(plain.find("cpp2::impl::cmp_less(_0,_1)") != std::string::npos);
    CHECK(plain.find("CPP2_INCLUDE_STD") == std::string::npos);
    CHECK(translate({"-clean-cpp1"}).find("#line") == std::string::npos);
    CHECK(translate({"-no-comparison-checks"}).find("_0<_1 && _1<=_2") != std::string::npos);
    CHECK(translate({"-include-std"}).find("#define CPP2_INCLUDE_STD         Yes\n") !=
          std::string::npos);
    CHECK(translate({"-im"}).find("#define CPP2_IMPORT_STD          Yes\n") != std::string::npos);
    CHECK(translate({"-im", "-in"}).find("CPP2_IMPORT_STD") == std::string::npos);
    CHECK(translate({"-emit-cppfront-info"}).starts_with("// Generated by cppfrontier "));

    const auto relative = run_cli(scratch, {"-q", "-cwd", scratch.string(),
        "-line-paths", "input.cpp2", "-o", "output.cpp"});
    CHECK(relative.exit_status == 0);
    CHECK(test_support::read_file(output).find("#line 1 \"" +
        std::filesystem::absolute(input).string() + "\"") != std::string::npos);

    const auto to_stdout = run_cli(scratch, {input.string(), "-o", "stdout"});
    CHECK(to_stdout.exit_status == 0);
    CHECK(to_stdout.output.find("auto f(") != std::string::npos);
    CHECK(to_stdout.output.find("... ok") == std::string::npos);
}

TEST_CASE("CLI -pure-cpp2 rejects Cpp1 lines", "[cli][options]") {
    const auto scratch = test_support::scratch_dir("cppfrontier-cli");
    const auto input = scratch / "input.cpp2";
    const auto output = (scratch / "out.cpp").string();
    test_support::write_file(input, "// comment\nmain: () = { }\n\nint f();\n");
    const auto result = run_cli(scratch, {"-p", input.string(), "-o", output});
    CHECK(result.exit_status == 1);
    CHECK(result.output.find(input.string() +
        "(4,1): error: pure-cpp2 switch disables Cpp1 syntax") != std::string::npos);

    // As upstream, a leading `#include` is Cpp1 syntax only in a file with Cpp2 code.
    test_support::write_file(input, "#include <vector>\nmain: () = { }\n");
    CHECK(run_cli(scratch, {"-p", input.string(), "-o", output}).output.find(
        "(1,1): error: pure-cpp2 switch disables Cpp1 syntax") != std::string::npos);
    test_support::write_file(input, "#include <vector>\n");
    CHECK(run_cli(scratch, {"-p", input.string(), "-o", output}).output.find(
        "(1,1): error: pure-cpp2 switch disables the preprocessor") != std::string::npos);

    test_support::write_file(input, "main: () = { }\n");
    const auto pure = run_cli(scratch, {"-p", input.string(), "-o", output});
    CHECK(pure.exit_status == 0);
    CHECK(test_support::read_file(output).find("#define CPP2_IMPORT_STD") != std::string::npos);
}

TEST_CASE("CLI -pure-cpp2 rejects a .h2 input, whatever the output name", "[cli][options][review]") {
    const auto scratch = test_support::scratch_dir("cppfrontier-cli");
    const auto source = scratch / "input.cpp2";
    const auto header = scratch / "lib.h2";
    test_support::write_file(source, "main: () = { }\n");
    test_support::write_file(header, "f: () -> int = 1;\n");
    CHECK(run_cli(scratch, {"-p", source.string(), "-o", (scratch / "bench").string()})
              .exit_status == 0);
    const auto rejected = run_cli(scratch, {"-p", header.string(), "-o",
                                            (scratch / "lib.cpp").string()});
    CHECK(rejected.exit_status == 1);
    CHECK(rejected.output.find("-pure-cpp2 is not supported for headers") != std::string::npos);
}

TEST_CASE("CLI writes a source map", "[cli][source-map]") {
    const auto scratch = test_support::scratch_dir("cppfrontier-cli");
    const auto input = scratch / "input.cpp2";
    const auto output = scratch / "output.cpp";
    const auto map = scratch / "output.map";
    test_support::write_file(input, "\nmain: () -> int = {\n    return 0;\n}\n");
    const auto result = run_cli(scratch, {"-q", "-clean-cpp1", input.string(), "-o",
        output.string(), "-source-map", map.string()});
    REQUIRE(result.exit_status == 0);
    const auto text = test_support::read_file(map);
    CHECK(text.starts_with("{\"version\":1,\"source\":\"" + input.string() +
                           "\",\"output\":\"" + output.string() + "\",\"lines\":["));
    // The definition's lines map to its source lines.
    CHECK(text.ends_with(",2,3,4]}\n"));
    const auto cpp1 = test_support::read_file(output);
    CHECK(std::count(text.begin(), text.end(), ',') ==
          std::count(cpp1.begin(), cpp1.end(), '\n') + 2);
}

TEST_CASE("CLI writes only the Cpp1 to stdout when an output goes there", "[cli][hunt]") {
    const auto scratch = test_support::scratch_dir("cppfrontier-cli");
    const auto input = scratch / "input.cpp2";
    const auto other = scratch / "other.cpp2";
    test_support::write_file(input, "p: @print type = { x: int = 1; }\nmain: () = { }\n");
    test_support::write_file(other, "f: () = { }\n");
    const auto stdout_of = [&](const std::string& command) {
        return test_support::run_process({"sh", "-c", "cd \"$3\" && " + command + " 2>/dev/null",
            CPPFRONTIER_CLI, input.string(), other.string(), scratch.string()},
            scratch, std::chrono::seconds{10});
    };
    for (const auto& command : {std::string{"exec \"$0\" stdin < \"$1\""},
                                std::string{"exec \"$0\" -o stdout \"$1\""},
                                std::string{"exec \"$0\" \"$2\" stdin < \"$1\""}}) {
        CAPTURE(command);
        const auto result = stdout_of(command);
        CHECK(result.exit_status == 0);
        CHECK(result.output.starts_with("#include \"cpp2util.h\""));
        CHECK(result.output.ends_with("auto main() -> int  {\n#line 2\n}\n"));
        CHECK(result.output.find("@print") == std::string::npos);
        CHECK(result.output.find(" ok ") == std::string::npos);
    }
}

TEST_CASE("CLI rejects a source map path that is the input or the output", "[cli][source-map][hunt]") {
    const auto scratch = test_support::scratch_dir("cppfrontier-cli");
    const auto input = scratch / "input.cpp2";
    const auto output = scratch / "input.cpp";
    const auto source = std::string{"main: () -> int = { return 0; }\n"};
    test_support::write_file(input, source);

    auto result = run_cli(scratch, {input.string(), "-source-map", input.string()});
    CHECK(result.exit_status == 1);
    CHECK(result.output.find("source map path " + input.string() + " is the input file") !=
          std::string::npos);
    CHECK(test_support::read_file(input) == source);

    result = run_cli(scratch, {input.string(), "-o", output.string(), "-source-map",
                               (scratch / "." / "input.cpp").string()});
    CHECK(result.exit_status == 1);
    CHECK(result.output.find("is also the output path") != std::string::npos);
    CHECK_FALSE(std::filesystem::exists(output));
}

TEST_CASE("CLI writes a source map or dependency file named stdout to the stream", "[cli][source-map][hunt]") {
    const auto scratch = test_support::scratch_dir("cppfrontier-cli");
    const auto& root = scratch;
    test_support::write_file(root / "input.cpp2", "main: () = { }\n");
    const auto stdout_of = [&](const std::string& options) {
        return test_support::run_process({"sh", "-c",
            "cd \"$1\" && exec \"$0\" input.cpp2 " + options + " 2>/dev/null",
            CPPFRONTIER_CLI, root.string()}, root, std::chrono::seconds{10});
    };
    auto result = stdout_of("-s stdout");
    CHECK(result.exit_status == 0);
    CHECK(result.output.starts_with(R"({"version":1,"source":"input.cpp2","output":"input.cpp",)"));
    CHECK(std::filesystem::exists(root / "input.cpp"));
    result = stdout_of("-MF stdout");
    CHECK(result.exit_status == 0);
    CHECK(result.output == "input.cpp: input.cpp2\n");
    CHECK_FALSE(std::filesystem::exists(root / "stdout"));
    // Two outputs cannot share the stream.
    for (const auto& options : {std::vector<std::string>{"-o", "stdout", "-s", "stdout"},
                                std::vector<std::string>{"-MF", "stdout", "-s", "stdout"}}) {
        auto all = std::vector<std::string>{"-cwd", root.string(), "input.cpp2"};
        all.insert(all.end(), options.begin(), options.end());
        result = run_cli(scratch, all);
        CHECK(result.exit_status == 1);
        CHECK(result.output.find(" path stdout is also the ") != std::string::npos);
    }
}

TEST_CASE("CLI reads the arguments after -- as input files", "[cli][hunt]") {
    const auto scratch = test_support::scratch_dir("cppfrontier-cli");
    test_support::write_file(scratch / "-input.cpp2", "main: () -> int = { return 0; }\n");

    auto result = run_cli(scratch, {"-cwd", scratch.string(), "--", "-input.cpp2"});
    CHECK(result.exit_status == 0);
    CHECK(std::filesystem::exists(scratch / "-input.cpp"));
    result = run_cli(scratch, {"-cwd", scratch.string(), "-input.cpp2"});
    CHECK(result.exit_status == 1);
    CHECK(result.output.find("unknown compiler flag name") != std::string::npos);
}

TEST_CASE("CLI can disable integer division checks", "[cli][division][options]") {
    const auto scratch = test_support::scratch_dir("cppfrontier-cli");
    const auto input = scratch / "input.cpp2";
    const auto output = scratch / "output.cpp";
    test_support::write_file(input,
        "main: () -> int = { divisor := 0; return 12 / divisor; }\n");

    const auto checked = run_cli(scratch, {input.string(), "-o", output.string()});
    REQUIRE(checked.exit_status == 0);
    CHECK(test_support::read_file(output).find("CPP2_ASSERT_NOT_ZERO") != std::string::npos);

    const auto unchecked = run_cli(scratch,
        {"-no-div-zero-checks", input.string(), "-o", output.string()});
    REQUIRE(unchecked.exit_status == 0);
    CHECK(test_support::read_file(output).find("CPP2_ASSERT_NOT_ZERO") == std::string::npos);
}

TEST_CASE("CLI can disable subscript and null-dereference checks", "[cli][options][mixed]") {
    const auto scratch = test_support::scratch_dir("cppfrontier-cli");
    const auto input = scratch / "input.cpp2";
    const auto output = scratch / "output.cpp";
    test_support::write_file(input, "f: (v: std::vector<int>, p: *int) -> int = v[1] + p*;\n");

    const auto checked = run_cli(scratch, {input.string(), "-o", output.string()});
    REQUIRE(checked.exit_status == 0);
    CHECK(test_support::read_file(output).find(
        "CPP2_ASSERT_IN_BOUNDS_LITERAL(v, 1) + *cpp2::impl::assert_not_null(p)") != std::string::npos);

    const auto unchecked = run_cli(scratch,
        {"-no-s", "-no-null-checks", input.string(), "-o", output.string()});
    REQUIRE(unchecked.exit_status == 0);
    CHECK(test_support::read_file(output).find("v[1] + *p") != std::string::npos);
}

TEST_CASE("CLI propagates restricted-runtime options", "[cli][options][exceptions][rtti]") {
    const auto scratch = test_support::scratch_dir("cppfrontier-cli");
    const auto input = scratch / "input.cpp2";
    const auto output = scratch / "output.cpp";
    test_support::write_file(input, "main: () -> int = { return 0; }\n");

    const auto result = run_cli(scratch,
        {"-fno-exceptions", "-fno-rtti", input.string(), "-o", output.string()});
    REQUIRE(result.exit_status == 0);
    const auto cpp1 = test_support::read_file(output);
    const auto exceptions = cpp1.find("#define CPP2_NO_EXCEPTIONS");
    const auto rtti = cpp1.find("#define CPP2_NO_RTTI");
    const auto include = cpp1.find("#include \"cpp2util.h\"");
    REQUIRE(exceptions != std::string::npos);
    REQUIRE(rtti != std::string::npos);
    REQUIRE(include != std::string::npos);
    CHECK(exceptions < include);
    CHECK(rtti < include);
}

TEST_CASE("CLI writes to a device such as /dev/null", "[cli]") {
    const auto scratch = test_support::scratch_dir("cppfrontier-cli");
    const auto input = scratch / "input.cpp2";
    test_support::write_file(input, "main: () -> int = { return 0; }\n");

    const auto result = run_cli(scratch, {input.string(), "-o", "/dev/null"});
    CHECK(result.exit_status == 0);
    CHECK(result.output.find("could not open") == std::string::npos);
}

TEST_CASE("CLI writes through a symbolic link and leaves other files alone", "[cli]") {
    const auto scratch = test_support::scratch_dir("cppfrontier-cli");
    const auto input = scratch / "input.cpp2";
    test_support::write_file(input, "main: () -> int = { return 0; }\n");
    const auto target = scratch / "target.cpp";
    const auto link = scratch / "link.cpp";
    test_support::write_file(target, "old\n");
    std::filesystem::create_symlink("target.cpp", link);
    test_support::write_file(scratch / "link.cpp.tmp", "keep\n");
    test_support::write_file(scratch / "target.cpp.tmp", "keep\n");

    const auto result = run_cli(scratch, {input.string(), "-o", link.string()});
    CHECK(result.exit_status == 0);
    CHECK(std::filesystem::is_symlink(link));
    CHECK(test_support::read_file(target).find("auto main() -> int") != std::string::npos);
    CHECK(test_support::read_file(scratch / "link.cpp.tmp") == "keep\n");
    CHECK(test_support::read_file(scratch / "target.cpp.tmp") == "keep\n");
    CHECK(std::count_if(std::filesystem::directory_iterator{scratch},
                        std::filesystem::directory_iterator{}, [](const auto& entry) {
                            return entry.path().extension() == ".tmp";
                        }) == 2);
}

TEST_CASE("CLI keeps an output file's mode and links, and writes it in a read-only directory",
          "[cli][review]") {
    namespace fs = std::filesystem;
    const auto scratch = test_support::scratch_dir("cppfrontier-cli");
    const auto input = scratch / "input.cpp2";
    test_support::write_file(input, "main: () -> int = { return 0; }\n");
    const auto written = [](const fs::path& path) {
        return test_support::read_file(path).find("auto main() -> int") != std::string::npos;
    };

    const auto executable = scratch / "mode.cpp";
    test_support::write_file(executable, "old\n");
    fs::permissions(executable, fs::perms::owner_all | fs::perms::group_read);
    CHECK(run_cli(scratch, {input.string(), "-o", executable.string()}).exit_status == 0);
    CHECK(written(executable));
    CHECK(fs::status(executable).permissions() == (fs::perms::owner_all | fs::perms::group_read));

    const auto linked = scratch / "linked.cpp";
    const auto other = scratch / "other.cpp";
    test_support::write_file(linked, "old\n");
    fs::create_hard_link(linked, other);
    CHECK(run_cli(scratch, {input.string(), "-o", linked.string()}).exit_status == 0);
    CHECK(written(other));

    const auto locked = scratch / "locked";
    fs::create_directory(locked);
    const auto inside = locked / "out.cpp";
    test_support::write_file(inside, "old\n");
    fs::permissions(locked, fs::perms::owner_read | fs::perms::owner_exec);
    const auto result = run_cli(scratch, {input.string(), "-o", inside.string()});
    fs::permissions(locked, fs::perms::owner_all);
    CHECK(result.exit_status == 0);
    CHECK(written(inside));
}

TEST_CASE("CLI searches -I directories for headers and writes a dependency file", "[cli][headers]") {
    const auto scratch = test_support::scratch_dir("cppfrontier-cli");
    const auto& root = scratch;
    std::filesystem::create_directories(root / "inc one");
    std::filesystem::create_directories(root / "inc2");
    test_support::write_file(root / "main.cpp2",
                             "#include \"a.h2\"\n#include \"b.h2\"\nmain: () = { }\n");
    test_support::write_file(root / "inc one" / "a.h2", "a: () = { }\n");
    test_support::write_file(root / "inc2" / "b.h2", "#include \"a.h2\"\nb: () = { }\n");
    auto result = run_cli(scratch, {"-cwd", root.string(), "main.cpp2"});
    CHECK(result.exit_status == 1);
    CHECK(result.output.find("main.cpp2(1,10): error: cannot find the header \"a.h2\" "
                             "(searched a.h2)") != std::string::npos);
    result = run_cli(scratch, {"-cwd", root.string(), "-I", "inc one", "-Iinc2", "main.cpp2",
                               "-MF", "main.d"});
    CHECK(result.exit_status == 0);
    CHECK(test_support::read_file(root / "main.d") ==
          "main.cpp: main.cpp2 \\\n  inc\\ one/a.h2 \\\n  inc2/b.h2\n"
          "\ninc\\ one/a.h2:\n\ninc2/b.h2:\n");
    // The rule's target is an output file, not stdout.
    for (const auto& to_stdout : {std::vector<std::string>{"main.cpp2", "-o", "stdout"},
                                  std::vector<std::string>{"stdin"}}) {
        auto all = std::vector<std::string>{"-cwd", root.string(), "-MF", "main.d"};
        all.insert(all.end(), to_stdout.begin(), to_stdout.end());
        result = run_cli(scratch, all);
        CHECK(result.exit_status == 1);
        CHECK(result.output.find("-MF requires an output file, not stdout") != std::string::npos);
    }
    CHECK(run_cli(scratch, {"-cwd", root.string(), "main.cpp2", "-MF", "main.cpp2"})
              .output.find("dependency file path main.cpp2 is the input file") != std::string::npos);
    CHECK(run_cli(scratch, {"-cwd", root.string(), "main.cpp2", "main.cpp2", "-MF", "x.d"})
              .output.find("-MF requires exactly one input file") != std::string::npos);
    // A failed translation removes the dependency file.
    CHECK(std::filesystem::exists(root / "main.d"));
    CHECK(run_cli(scratch, {"-cwd", root.string(), "main.cpp2", "-MF", "main.d"}).exit_status == 1);
    CHECK_FALSE(std::filesystem::exists(root / "main.d"));
}

TEST_CASE("CLI reports Clang's error in an included header on the header's Cpp2 line", "[cli][headers][clang]") {
    const auto scratch = test_support::scratch_dir("cppfrontier-cli");
    const auto& root = scratch;
    test_support::write_file(root / "main.cpp2", "#include \"lib.h2\"\nmain: () -> int = f();\n");
    test_support::write_file(root / "lib.h2", "g: () -> int = 1;\nf: () -> int = {\n    x: int = \"text\";\n    return x;\n}\n");
    const auto result = run_cli(scratch, {"-cwd", root.string(), "main.cpp2"});
    CHECK(result.exit_status == 1);
    CHECK(result.output.find("lib.h2(3,14): error: ") != std::string::npos);
    CHECK(result.output.find("lib.h2:3:") == std::string::npos);
    CHECK_FALSE(std::filesystem::exists(root / "main.cpp"));
}

TEST_CASE("CLI neither replaces nor removes a header that the input includes", "[cli][headers][hunt]") {
    const auto scratch = test_support::scratch_dir("cppfrontier-cli");
    const auto& root = scratch;
    std::filesystem::create_directories(root / "inc");
    test_support::write_file(root / "main.cpp2", "#include \"a.h2\"\nmain: () = { }\n");
    test_support::write_file(root / "bad.cpp2", "#include \"a.h2\"\nmain: () = { x: int; }\n");
    test_support::write_file(root / "inc" / "a.h2", "a: () = { }\n");
    for (const auto& [arguments, message] : std::vector<std::pair<std::vector<std::string>, std::string>>{
             {{"main.cpp2", "-o", "inc/a.h2"}, "output path inc/a.h2 is a header"},
             {{"main.cpp2", "-MF", "./inc/a.h2"}, "dependency file path ./inc/a.h2 is a header"},
             {{"main.cpp2", "-source-map", "inc/a.h2"}, "source map path inc/a.h2 is a header"},
             {{"bad.cpp2", "-o", "inc/a.h2"}, "local variable x is never initialized"},
             {{"bad.cpp2", "-MF", "inc/a.h2"}, "local variable x is never initialized"},
             {{"bad.cpp2", "-source-map", "./inc/a.h2"}, "local variable x is never initialized"}}) {
        auto all = std::vector<std::string>{"-cwd", root.string(), "-Iinc"};
        all.insert(all.end(), arguments.begin(), arguments.end());
        const auto result = run_cli(scratch, all);
        CHECK(result.exit_status == 1);
        CHECK(result.output.find(message) != std::string::npos);
        CHECK(test_support::read_file(root / "inc" / "a.h2") == "a: () = { }\n");
    }
}

TEST_CASE("CLI keeps unmoved the last uses Clang's decision round finds, also in a header", "[cli][decision-round]") {
    const auto scratch = test_support::scratch_dir("cppfrontier-cli");
    test_support::write_file(scratch / "util.h2", R"(swapped: () -> std::string = {
    x: std::string = "x";
    y: std::string = "y";
    std::swap(x, y);
    return x;
}
)");
    test_support::write_file(scratch / "main.cpp2", R"(#include "util.h2"
main: () = {
    s: std::string = "old";
    old := std::exchange(s, "new");
    std::cout << swapped() << old << "\n";
}
)");
    const auto result = run_cli(scratch, {"-cwd", scratch.string(), "-verbose", "main.cpp2"});
    INFO(result.output);
    CHECK(result.exit_status == 0);
    CHECK(result.output.find("   Clang 2 parses, 2 last uses kept unmoved") != std::string::npos);
    CHECK(test_support::read_file(scratch / "main.cpp").find("std::exchange(s, \"new\")") !=
          std::string::npos);
    const auto translated =
        run_cli(scratch, {"-cwd", scratch.string(), "-verbose", "-translate-only", "main.cpp2"});
    CHECK(translated.exit_status == 0);
    CHECK(translated.output.find("   Clang") == std::string::npos);
}

TEST_CASE("CLI reports an invalidated borrow unless -no-invalidated-view", "[cli][invalidated-view]") {
    const auto scratch = test_support::scratch_dir("cppfrontier-cli");
    test_support::write_file(scratch / "grow.cpp2", R"(main: () = {
    v: std::vector<int> = (1, 2);
    p := v[0]&;
    v.push_back(3);
    std::cout << p*;
}
)");
    const auto reported = run_cli(scratch, {"-cwd", scratch.string(), "grow.cpp2"});
    INFO(reported.output);
    CHECK(reported.exit_status == 1);
    CHECK(reported.output.find("grow.cpp2(5,18): error: p refers into v, which 'v.push_back(3)' on line 4 may "
                               "invalidate") != std::string::npos);
    const auto off = run_cli(scratch, {"-cwd", scratch.string(), "-no-invalidated-view", "grow.cpp2"});
    INFO(off.output);
    CHECK(off.exit_status == 0);
}

TEST_CASE("CLI warns of a use after a move unless -no-use-after-move", "[cli][use-after-move]") {
    const auto scratch = test_support::scratch_dir("cppfrontier-cli");
    test_support::write_file(scratch / "moved.cpp2", R"(take: (move s: std::string) = { std::cout << s; }
main: () = {
    s: std::string = "a";
    take(move s);
    std::cout << s;
}
)");
    const auto reported = run_cli(scratch, {"-cwd", scratch.string(), "moved.cpp2"});
    INFO(reported.output);
    CHECK(reported.exit_status == 0);
    CHECK(reported.output.find("moved.cpp2(5,18): warning: s was moved on line 4 and is used here") !=
          std::string::npos);
    const auto off = run_cli(scratch, {"-cwd", scratch.string(), "-no-use-after-move", "moved.cpp2"});
    INFO(off.output);
    CHECK(off.exit_status == 0);
    CHECK(off.output.find("warning") == std::string::npos);
}

TEST_CASE("CLI reports a borrow of a local stored where it outlives the function unless -no-escaping-store",
          "[cli][escaping-store]") {
    const auto scratch = test_support::scratch_dir("cppfrontier-cli");
    test_support::write_file(scratch / "keep.cpp2", R"(keep: (inout v: std::vector<*int>) = {
    x: int = 1;
    v.push_back(x&);
}
main: () = { }
)");
    const auto reported = run_cli(scratch, {"-cwd", scratch.string(), "keep.cpp2"});
    INFO(reported.output);
    CHECK(reported.exit_status == 1);
    CHECK(reported.output.find("keep.cpp2(3,5): error: this stores a borrow of x in v, which outlives the function, "
                               "while x ends with it") != std::string::npos);
    const auto off = run_cli(scratch, {"-cwd", scratch.string(), "-no-escaping-store", "keep.cpp2"});
    INFO(off.output);
    CHECK(off.exit_status == 0);
}

#endif
