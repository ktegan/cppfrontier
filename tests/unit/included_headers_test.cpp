#include <catch2/catch_all.hpp>
#include "test_support.hpp"

#include <cppfrontier/translator.hpp>

#include <filesystem>
#include <fstream>
#include <map>
#include <string>

namespace {

// A directory of files that is removed afterwards.
struct header_files final {
    test_support::scratch_dir root;

    explicit header_files(std::string_view name) : root{name} {}

    auto write(const std::string& path, std::string_view text) const -> std::string {
        const auto full = root / path;
        std::filesystem::create_directories(full.parent_path());
        test_support::write_file(full, text);
        return full.string();
    }
};

auto translate(const std::string& source, const cppfrontier::translation_options& options)
    -> cppfrontier::translation_result {
    return cppfrontier::translator{}.translate_source(source, options);
}

// Options that read `headers` by file name, and no other file.
auto reading(std::map<std::string, std::string> headers) -> cppfrontier::translation_options {
    auto options = cppfrontier::translation_options{};
    options.read_file = [headers = std::move(headers)](const std::string& path)
        -> std::optional<std::string> {
        const auto found = headers.find(std::filesystem::path{path}.filename().string());
        return found != headers.end() ? std::optional{found->second} : std::nullopt;
    };
    return options;
}

auto errors(const cppfrontier::translation_result& result) -> std::vector<std::string> {
    auto found = std::vector<std::string>{};
    for (const auto& value : result.diagnostics) {
        if (value.severity == cppfrontier::diagnostic_severity::error) {
            found.push_back(std::to_string(value.span.begin.line) + ":" +
                            std::to_string(value.span.begin.column) + " " + value.message);
        }
    }
    return found;
}

}

TEST_CASE("an included header is found beside its includer, then in the include directories",
          "[headers]") {
    const auto files = header_files{"cppfrontier-headers-search"};
    const auto main = files.write("src/main.cpp2",
        "#include \"a.h2\"\n#include \"lib/b.h2\"\nmain: () = { }\n");
    files.write("src/a.h2", "#include \"c.h2\"\na: () -> int = 1;\n");
    // `c.h2` is beside `a.h2`, and `lib/b.h2` only in the include directory.
    files.write("src/c.h2", "c: () -> int = 3;\n");
    files.write("include/lib/b.h2", "#include \"d.h2\"\nb: () -> int = 2;\n");
    // `d.h2` is not beside `b.h2`, so it is found in the include directory.
    files.write("include/d.h2", "d: () -> int = 4;\n");
    auto options = cppfrontier::translation_options{};
    options.source_path = main;
    options.include_directories = {(files.root / "include").string()};
    const auto result = translate(test_support::read_file(main), options);
    CAPTURE(errors(result));
    REQUIRE_FALSE(result.has_errors());
    const auto relative = [&](const std::string& path) {
        return std::filesystem::path{path}.lexically_relative(files.root).string();
    };
    REQUIRE(result.headers.size() == 4);
    CHECK(relative(result.headers[0]) == "src/a.h2");
    CHECK(relative(result.headers[1]) == "src/c.h2");
    CHECK(relative(result.headers[2]) == "include/lib/b.h2");
    CHECK(relative(result.headers[3]) == "include/d.h2");
    // The output includes each header's `.h` as written.
    CHECK(result.cpp1.find("#include \"lib/b.h\"") != std::string::npos);
}

TEST_CASE("an angle-bracket header is found only in the include directories", "[headers][hunt]") {
    const auto files = header_files{"cppfrontier-headers-angle"};
    const auto main = files.write("src/main.cpp2",
        "#include <lib/kit.h2>\nmain: () -> int = kit();\n");
    // A `lib/kit.h2` beside the includer is not searched.
    files.write("src/lib/kit.h2", "other: () -> int = 1;\n");
    files.write("inc/lib/kit.h2", "kit: () -> int = 2;\n");
    auto options = cppfrontier::translation_options{};
    options.source_path = main;
    options.include_directories = {(files.root / "inc").string()};
    auto result = translate(test_support::read_file(main), options);
    CAPTURE(errors(result));
    REQUIRE_FALSE(result.has_errors());
    REQUIRE(result.headers.size() == 1);
    CHECK(std::filesystem::path{result.headers[0]}.lexically_relative(files.root) == "inc/lib/kit.h2");
    CHECK(result.cpp1.find("#include <lib/kit.h>\n") != std::string::npos);
    options.include_directories.clear();
    result = translate(test_support::read_file(main), options);
    CHECK(errors(result) == std::vector<std::string>{
        "1:10 cannot find the header <lib/kit.h2> (searched no include directory)"});
    // A file without Cpp2 is rewritten too.
    auto cpp1_only = reading({{"kit.h2", "int k();\n"}});
    cpp1_only.include_directories = {"inc"};
    CHECK(translate("#include <lib/kit.h2>\n", cpp1_only).cpp1 == "#include <lib/kit.h>\n");
    // `-pure-cpp2` allows it, as `"x.h2"`.
    cpp1_only.pure_cpp2 = true;
    CHECK_FALSE(translate("#include <lib/kit.h2>\nmain: () = { }\n", cpp1_only).has_errors());
}

TEST_CASE("a header that cannot be found is an error naming the paths searched", "[headers]") {
    const auto files = header_files{"cppfrontier-headers-missing"};
    const auto main = files.write("main.cpp2", "f: () = { }\n  #include \"gone.h2\" // x\n");
    auto options = cppfrontier::translation_options{};
    options.source_path = main;
    options.include_directories = {(files.root / "inc").string()};
    const auto result = translate(test_support::read_file(main), options);
    REQUIRE(errors(result) == std::vector<std::string>{
        "2:12 cannot find the header \"gone.h2\" (searched " + (files.root / "gone.h2").string() +
        ", " + (files.root / "inc" / "gone.h2").string() + ")"});
    CHECK(result.diagnostics.front().code == "include-not-found");
    CHECK(result.cpp1.empty());
    // A directory is not a header.
    std::filesystem::create_directories(files.root / "gone.h2");
    CHECK(translate(test_support::read_file(main), options).diagnostics.front().code ==
          "include-not-found");
    // The compiler may skip an `#if` group, so one there that is not found
    // adds nothing; one after the group is still an error.
    const auto guarded = translate(
        "#if __has_include(\"gone.h2\")\n#include \"gone.h2\"\n#elif 1\n#include \"gone.h2\"\n"
        "#endif\nf: () = { }\n#include \"gone.h2\"\n", options);
    REQUIRE(guarded.diagnostics.size() == 1);
    CHECK(guarded.diagnostics.front().span.begin.line == 7);
    // A file that cannot be read is not searched past.
    std::filesystem::remove(files.root / "gone.h2");
    const auto locked = files.write("gone.h2", "g: () = { }\n");
    files.write("inc/gone.h2", "g: () = { }\n");
    std::filesystem::permissions(locked, std::filesystem::perms::none);
    if (!std::ifstream{locked}) {
        CHECK(errors(translate(test_support::read_file(main), options)) == std::vector<std::string>{
            "2:12 cannot read the header \"gone.h2\" (" + locked + ")"});
    }
    std::filesystem::permissions(locked, std::filesystem::perms::owner_all);
}

TEST_CASE("a header with errors is one error at its include line", "[headers]") {
    auto options = test_support::with_headers({}, {
        {"bad.h2", "f: () -> int = 1\ng: () = { x := ; }\n"},
        {"outer.h2", "#include \"missing_here.h2\"\n#include \"bad.h2\"\n"},
        {"missing_here.h2", "#include \"nowhere.txt.h2\"\n"},
    });
    const auto read = options.read_file;
    options.read_file = [read](const std::string& path) -> std::optional<std::string> {
        if (path.ends_with("nowhere.txt.h2")) return std::nullopt;
        return read(path);
    };
    auto result = translate("#include \"bad.h2\"\nmain: () = { }\n", options);
    CHECK(errors(result) == std::vector<std::string>{
        "1:10 the header \"bad.h2\" (bad.h2) has errors, the first at bad.h2(1,16): "
        "expected ';' at the end of the declaration"});
    CHECK(result.diagnostics.front().code == "include-error");
    // Errors of a header the header includes are errors of the header, and
    // the first is that header's; a header included again with errors is
    // reported again.
    result = translate("#include \"outer.h2\"\n#include \"bad.h2\"\nmain: () = { }\n", options);
    CHECK(errors(result) == std::vector<std::string>{
        "1:10 the header \"outer.h2\" (outer.h2) has errors, the first at "
        "missing_here.h2(1,10): cannot find the header \"nowhere.txt.h2\" (searched "
        "nowhere.txt.h2)",
        "2:10 the header \"bad.h2\" (bad.h2) has errors, the first at bad.h2(1,16): "
        "expected ';' at the end of the declaration"});
    // One in an `#if` group, which the compiler may skip, adds nothing.
    result = translate("#if __has_include(\"bad.h2\")\n#include \"bad.h2\"\n#endif\n"
                       "main: () = { }\n#include \"bad.h2\"\n", options);
    CHECK(errors(result) == std::vector<std::string>{
        "5:10 the header \"bad.h2\" (bad.h2) has errors, the first at bad.h2(1,16): "
        "expected ';' at the end of the declaration"});
}

TEST_CASE("a whole-file include guard is no #if group", "[headers][hunt]") {
    const auto options = reading({
        {"guarded.h2", "// g\n#ifndef G\n#define G\n#include \"gone.h2\"\n#endif // G\n"},
        {"open.h2", "#ifndef G\n#define G\n#include \"gone.h2\"\n#endif\nx: int = 1;\n"},
        {"other.h2", "#ifndef G\n#define H\n#include \"gone.h2\"\n#endif\n"},
    });
    CHECK(errors(translate("#include \"guarded.h2\"\nmain: () = { }\n", options)) ==
          std::vector<std::string>{
              "1:10 the header \"guarded.h2\" (guarded.h2) has errors, the first at "
              "guarded.h2(4,10): cannot find the header \"gone.h2\" (searched gone.h2)"});
    CHECK(errors(translate("#ifndef M\n#define M\n#include \"gone.h2\"\nmain: () = { }\n#endif\n",
                           options)) ==
          std::vector<std::string>{"3:10 cannot find the header \"gone.h2\" (searched gone.h2)"});
    // Code after the `#endif`, or a `#define` of another name, makes an `#if` group.
    CHECK_FALSE(translate("#include \"open.h2\"\nmain: () = { }\n", options).has_errors());
    CHECK_FALSE(translate("#include \"other.h2\"\nmain: () = { }\n", options).has_errors());
}

TEST_CASE("an include continued across a line splice is read and rewritten", "[headers][hunt]") {
    const auto options = reading({{"h.h2", "hx: () -> int = 7;\n"}});
    auto result = translate("#include \\\n  \"h.h2\"\nmain: () -> int = hx();\n", options);
    CAPTURE(errors(result));
    REQUIRE_FALSE(result.has_errors());
    CHECK(result.headers == std::vector<std::string>{"h.h2"});
    CHECK(result.cpp1.find("#include \\\n  \"h.h\"\n") != std::string::npos);
    result = translate("#include \\\n  \"gone.h2\"\nmain: () = { }\n", options);
    CHECK(errors(result) == std::vector<std::string>{
        "2:3 cannot find the header \"gone.h2\" (searched gone.h2)"});
    // A file without Cpp2 is rewritten too.
    result = translate("#include \\\n\"h.h2\"\n", options);
    CHECK(result.cpp1 == "#include \\\n\"h.h\"\n");
}

TEST_CASE("cycles, repeats and diamonds of headers read each header once", "[headers]") {
    auto reads = std::make_shared<std::map<std::string, int>>();
    const auto headers = std::map<std::string, std::string>{
        // A cycle through the input and a header that includes itself.
        {"a.h2", "#include \"b.h2\"\n#include \"a.h2\"\n#include \"main.cpp2.h2\"\na: () = { }\n"},
        {"b.h2", "#include \"./a.h2\"\n#include \"d.h2\"\nb: () = { }\n"},
        {"c.h2", "#include \"d.h2\"\nc: () = { }\n"},
        {"d.h2", "d: () = { }\n"},
        {"main.cpp2.h2", "#include \"a.h2\"\n"},
    };
    auto options = cppfrontier::translation_options{};
    options.source_path = "main.cpp2.h2";
    options.read_file = [reads, headers](const std::string& path) -> std::optional<std::string> {
        const auto name = std::filesystem::path{path}.filename().string();
        ++(*reads)[name];
        const auto found = headers.find(name);
        return found != headers.end() ? std::optional{found->second} : std::nullopt;
    };
    const auto result = translate(
        "#include \"a.h2\"\n#include \"c.h2\"\n#include \"a.h2\"\n#include \"d.h2\"\nmain: () = { }\n",
        options);
    CAPTURE(errors(result));
    CHECK_FALSE(result.has_errors());
    CHECK(result.headers == std::vector<std::string>{"a.h2", "b.h2", "d.h2", "c.h2"});
    for (const auto& [name, count] : *reads) {
        CAPTURE(name);
        CHECK(count == 1);
    }
}

TEST_CASE("a header read in a cycle that uses a type the cycle declares later is an error",
          "[headers][hunt]") {
    const auto cycle = [](std::string b) {
        return reading({
            {"a.h2", "#include \"b.h2\"\nns: namespace = {\n"
                     "A: type = { public x: int = 1; }\n}\n"},
            {"b.h2", "#include \"a.h2\"\n" + std::move(b)},
        });
    };
    const auto main = std::string{"#include \"a.h2\"\nmain: () = { }\n"};
    auto result = translate(main, cycle("ns: namespace = {\nB: type = { public a: A = (); }\n}\n"
                                        "f: (b: ns::B) -> ns::A = b.a;\n"));
    CHECK(errors(result) == std::vector<std::string>{
        "1:10 the header \"a.h2\" (a.h2) has errors, the first at b.h2(3,23): 'A' is declared by "
        "a.h2, which includes this header: declare both types in one header or break the cycle"});
    // A type the header declares itself, also on a Cpp1 line, a member and
    // another namespace's `A` are seen.
    for (const auto* b : {"A: type = { }\nf: (a: A) -> int = 0;\n",
                          "namespace ns { struct A; }\nf: (a: std::unique_ptr<ns::A>) -> int = 0;\n",
                          "f: (s: std::string) -> int = s.A + other::A;\n"}) {
        CAPTURE(b);
        result = translate(main, cycle(b));
        CAPTURE(errors(result));
        CHECK_FALSE(result.has_errors());
    }
    // The input may be the file the cycle reaches.
    auto input = cycle("f: (a: ns::A) -> ns::A = a;\n");
    input.source_path = "a.h2";
    result = translate("// a\n#include \"b.h2\"\nns: namespace = {\n"
                       "A: type = { public x: int = 1; }\n}\n", input);
    CHECK(errors(result) == std::vector<std::string>{
        "2:10 the header \"b.h2\" (b.h2) has errors, the first at b.h2(2,8): 'A' is declared "
        "by a.h2, which includes this header: declare both types in one header or break the "
        "cycle"});
}

TEST_CASE("a header read in a cycle that uses a function or object the cycle declares later "
          "is an error", "[headers][hunt]") {
    const auto main = std::string{"#include \"a.h2\"\nmain: () = { }\n"};
    const auto first_error = [&](std::string a, std::string b) {
        const auto result = translate(main, reading({
            {"a.h2", std::move(a)},
            {"b.h2", "#include \"a.h2\"\n" + std::move(b)},
        }));
        const auto found = errors(result);
        return found.empty() ? std::string{} : found.front();
    };
    // An `#include` among the leading lines precedes every declaration of its file.
    const auto leading = std::string{"#include \"b.h2\"\nns: namespace = {\n"
                                     "A: type = { public x: int = 1; }\n"
                                     "f: (a: A) -> int = a.x;\nk: int == 5;\n}\n"};
    CHECK(first_error(leading, "ns: namespace = {\ng: (x: int) -> int = f(x) * k;\n}\n") ==
          "1:10 the header \"a.h2\" (a.h2) has errors, the first at b.h2(3,22): 'f' is declared "
          "by a.h2, which includes this header: declare it before that #include or break the "
          "cycle");
    CHECK(first_error(leading, "g: () -> int = ns::k;\n").find("b.h2(2,16): 'k' is declared") !=
          std::string::npos);
    CHECK(first_error(leading, "g: (p: *ns::A) -> int = 0;\n").find("b.h2(2,9): 'A'") !=
          std::string::npos);
    CHECK(first_error(leading, "g: (x) -> int = ns::f(x);\n").find("b.h2(2,17): 'f'") !=
          std::string::npos);
    // An unqualified call in a template finds the function where it is instantiated.
    CHECK(first_error(leading, "ns: namespace = {\ng: (x) -> int = f(x);\n}\n").empty());
}

TEST_CASE("a header read in a cycle from an #include after a code line leaves its uses to Cpp1",
          "[headers][hunt]") {
    // A type that an earlier type holds whole is defined before the
    // `#include`, and the others may be: none of these uses is reported.
    const auto a = std::string{"ns: namespace = {\nE: type = { public a: A = (); }\n}\n"
                               "#include \"b.h2\"\nns: namespace = {\n"
                               "A: type = { public x: int = 1; }\n"
                               "f: (a: A) -> int = a.x;\nk: int == 5;\n}\n"};
    for (const auto* b : {"g: () -> int = ns::A().x;\n",
                          "g: (p: *ns::A, copy q: ns::A) -> *ns::A = p;\n",
                          "g: (a: ns::A) -> int = ns::f(a) + ns::k;\n"}) {
        CAPTURE(b);
        const auto result = translate("#include \"a.h2\"\nmain: () = { }\n", reading({
            {"a.h2", a},
            {"b.h2", "#include \"a.h2\"\n" + std::string{b}},
        }));
        CAPTURE(errors(result));
        CHECK_FALSE(result.has_errors());
    }
}

TEST_CASE("headers nested too deep are an error, not a crash", "[headers]") {
    auto options = cppfrontier::translation_options{};
    options.read_file = [](const std::string& path) -> std::optional<std::string> {
        const auto name = std::filesystem::path{path}.stem().string();
        const auto number = std::stoi(name.substr(1));
        return "#include \"h" + std::to_string(number + 1) + ".h2\"\n";
    };
    const auto result = translate("#include \"h0.h2\"\nmain: () = { }\n", options);
    CHECK(errors(result) == std::vector<std::string>{
        "1:10 the header \"h0.h2\" (h0.h2) has errors, the first at h199.h2(1,10): the "
        "header \"h200.h2\" is nested in more than 200 headers"});
    CHECK(result.headers.size() == 200);
}

TEST_CASE("a named return type avoids the names its headers take", "[headers][hunt]") {
    // `h.h2` declares `f_ret` in `N`, which its using-directive makes one
    // scope with the file scope, and `g_ret` through `g`'s named results.
    const auto options = reading({
        {"h.h2", "#include \"i.h2\"\nN: namespace = { f_ret: int = 0; }\nusing N::_;\n"},
        {"i.h2", "g: () -> (a: int) = { a = 1; }\nk_retx: int = 0;\n"},
    });
    const auto result = translate("#include \"h.h2\"\nf: () -> (a: int) = { a = 1; }\n"
                                  "g: (x: int) -> (a: int) = { a = x; }\n"
                                  "k: () -> (a: int) = { a = 1; }\nmain: () = { }\n", options);
    CAPTURE(errors(result));
    REQUIRE_FALSE(result.has_errors());
    CHECK(result.cpp1.find("using f_ret_2 =") != std::string::npos);
    CHECK(result.cpp1.find("using g_ret_2 =") != std::string::npos);
    CHECK(result.cpp1.find("using k_ret =") != std::string::npos);
}

TEST_CASE("an @ordered type warns of a member of a header's partially ordered type",
          "[headers][hunt]") {
    const auto options = reading({{"h.h2",
        "hm: namespace = {\n    loose: @partially_ordered_value type = { public d: double = 0.0; }\n"
        "    real: type == double;\n}\n"}});
    const auto result = translate("#include \"h.h2\"\n"
                                  "a: @ordered type = { public p: hm::loose = (); }\n"
                                  "b: @ordered type = { public r: hm::real = 1.0; }\n", options);
    CAPTURE(errors(result));
    REQUIRE_FALSE(result.has_errors());
    auto warned = std::vector<std::string>{};
    for (const auto& value : result.diagnostics) {
        if (value.code == "ordered-floating-member") {
            warned.push_back(std::to_string(value.span.begin.line) + ":" + value.message);
        }
    }
    CHECK(warned == std::vector<std::string>{
        "2:'p' is a hm::loose, which is only partially ordered, so the memberwise operator<=> of "
        "this @ordered type is deleted - use @partially_ordered, or write operator<=>",
        "3:'r' is a hm::real, which is only partially ordered, so the memberwise operator<=> of "
        "this @ordered type is deleted - use @partially_ordered, or write operator<=>"});
}
