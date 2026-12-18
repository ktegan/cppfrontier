#include <catch2/catch_all.hpp>
#include <cppfrontier/translator.hpp>

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

#include "test_support.hpp"
#include "../support/typed_translation.hpp"

namespace {

// The tests' sources use `@adt`, so both enable experiment `adt`.
auto adt_options() -> cppfrontier::translation_options {
    auto options = cppfrontier::translation_options{};
    REQUIRE(options.experiments.enable("adt"));
    return options;
}

auto patterns_options() -> cppfrontier::translation_options {
    auto options = adt_options();
    REQUIRE(options.experiments.enable("patterns"));
    return options;
}

// Compiles and runs `cpp1`, returning the program's output, or "compile failed: ...".
auto compile_and_run(const std::string& cpp1, const std::string& name) -> std::string {
    const auto scratch = test_support::scratch_dir("cppfrontier-" + name);
    const auto cpp1_path = scratch / (name + ".cpp");
    const auto executable_path = scratch / name;
    test_support::write_file(cpp1_path, cpp1);
    const auto compiler_result = test_support::run_process({CPPFRONTIER_GXX, "-std=c++23", "-I",
        CPPFRONTIER_RUNTIME_INCLUDE, "-o", executable_path.string(), cpp1_path.string()}, scratch,
        std::chrono::seconds{60});
    if (compiler_result.timed_out || compiler_result.exit_status != 0) {
        return "compile failed: " + compiler_result.output;
    }
    return test_support::run_process({executable_path.string()}, scratch,
                                     std::chrono::seconds{10}).output;
}

auto find_diagnostic(const cppfrontier::translation_result& result, std::string_view code)
    -> const cppfrontier::diagnostic* {
    const auto found = std::find_if(result.diagnostics.begin(), result.diagnostics.end(),
        [&](const cppfrontier::diagnostic& value) { return value.code == code; });
    return found == result.diagnostics.end() ? nullptr : &*found;
}

constexpr auto types_source = std::string_view{
    "Shape: @adt type = {\n"
    "    Circle: (r: double);\n"
    "    Rect:   (w: double, h: double);\n"
    "    Empty:  ();\n"
    "}\n"
    "Color: @enum type = { red; green; }\n"};

constexpr auto describe_source = std::string_view{
    "describe: (s: Shape) -> std::string = inspect s -> std::string {\n"
    "    is Shape::Circle(r) if r > 1.0 = \"big circle \" + std::to_string(r);\n"
    "    is Shape::Circle(r) = \"circle \" + std::to_string(r);\n"
    "    is Shape::Rect(w, _) as rect = \"rect \" + std::to_string(w) + \" \""
    " + std::to_string(rect.h);\n"
    "    is Shape::Empty = \"empty\";\n"
    "};\n"};

}

TEST_CASE("patterns lower bindings, guards and alternatives into the inspect chain",
          "[experiments][patterns]") {
    const auto result = cppfrontier::translator{}.translate_source(
        std::string{types_source} + std::string{describe_source} +
        "kind: (s: Shape) -> int = inspect s -> int {\n"
        "    is Shape::Circle | Shape::Rect as x = 1;\n"
        "    is _ = 0;\n"
        "};\n"
        "sum: (p: std::pair<int, int>) -> int = inspect p -> int {\n"
        "    is (a, b) if a > b = a - b;\n"
        "    is (a, b) = a + b;\n"
        "};\n",
        patterns_options());
    for (const auto& diagnostic : result.diagnostics) INFO(diagnostic.message);
    INFO(result.cpp1);
    REQUIRE_FALSE(result.has_errors());
    const auto has = [&](std::string_view fragment) {
        return result.cpp1.find(fragment) != std::string::npos;
    };
    // A guard: bindings, then the guard, falling through to the next alternative.
    // The alternative is left out where its pattern cannot match, and the
    // bindings are made where the subject converts, which a template may not.
    CHECK(has("if constexpr( !std::is_same_v<decltype(cpp2::impl::is<Shape::Circle>(__cpp2_expr)), "
              "std::false_type> ) { "
              "if (cpp2::impl::is<Shape::Circle>(__cpp2_expr)) { if constexpr( requires{"
              "cpp2::impl::bound_value<Shape::Circle>(__cpp2_expr);} ) if constexpr( !std::is_same_v<"
              "CPP2_TYPEOF((cpp2::impl::bound_value<Shape::Circle>(__cpp2_expr))), cpp2::nonesuch_> ) { "
              "[[maybe_unused]] auto&& [r] = "
              "cpp2::impl::bound_value<Shape::Circle>(__cpp2_expr); if (cpp2::impl::cmp_greater(r,1.0)) { "
              "static_assert(requires { std::string{\"big circle \" + std::to_string(r)}; }, "
              "\"inspect alternative value does not initialize the result type\"); "
              "return std::string{\"big circle \" + std::to_string(r)}; } } } }"));
    CHECK(has("\n    if constexpr( !std::is_same_v<decltype(cpp2::impl::is<Shape::Circle>(__cpp2_expr)), "
              "std::false_type> ) { "
              "if (cpp2::impl::is<Shape::Circle>(__cpp2_expr)) { if constexpr( requires{"
              "cpp2::impl::bound_value<Shape::Circle>(__cpp2_expr);} ) if constexpr( !std::is_same_v<"
              "CPP2_TYPEOF((cpp2::impl::bound_value<Shape::Circle>(__cpp2_expr))), cpp2::nonesuch_> ) { "
              "[[maybe_unused]] auto&& [r] = "
              "cpp2::impl::bound_value<Shape::Circle>(__cpp2_expr); static_assert("));
    // A wildcard field and a binding of the matched case.
    CHECK(has("[[maybe_unused]] auto&& [w, __cpp2_unused_0] = cpp2::impl::bound_value<Shape::Rect>"
              "(__cpp2_expr); [[maybe_unused]] auto&& rect = cpp2::impl::bound_value<Shape::Rect>"
              "(__cpp2_expr); "));
    // Exhaustive over the cases: no `is _`, so the chain ends in `std::terminate()`.
    CHECK(has("return std::string{\"empty\"}; } } std::terminate();"));
    // Alternatives bind the subject itself, where a test may succeed.
    CHECK(has("if constexpr( !std::is_same_v<"
              "decltype(cpp2::impl::is<Shape::Circle>(__cpp2_expr)), std::false_type> || "
              "!std::is_same_v<decltype(cpp2::impl::is<Shape::Rect>(__cpp2_expr)), "
              "std::false_type> ) { if (cpp2::impl::is<Shape::Circle>(__cpp2_expr) || "
              "cpp2::impl::is<Shape::Rect>(__cpp2_expr)) { [[maybe_unused]] auto&& x = __cpp2_expr; "));
    // A tuple pattern destructures the subject and matches unconditionally.
    CHECK(has("{ [[maybe_unused]] auto&& [a, b] = __cpp2_expr; if (cpp2::impl::cmp_greater(a,b))"));
    CHECK(has("{ [[maybe_unused]] auto&& [a, b] = __cpp2_expr; static_assert(requires { int{a + b}; }, "
              "\"inspect alternative value does not initialize the result type\"); return int{a + b}; }"));
    CHECK_FALSE(has("else if (cpp2::impl::is"));
}

TEST_CASE("patterns match, bind and guard at runtime", "[experiments][patterns]") {
    const auto result = cppfrontier::translator{}.translate_source(
        std::string{types_source} + std::string{describe_source} +
        "kind: (s: Shape) -> int = inspect s -> int {\n"
        "    is Shape::Circle | Shape::Rect as x = 1;\n"
        "    is Shape::Empty = 0;\n"
        "};\n"
        "name: (c: Color) -> std::string = inspect c -> std::string {\n"
        "    is (Color::red) = \"red\";\n"
        "    is (Color::green) = \"green\";\n"
        "};\n"
        "sum: (p: std::pair<int, int>) -> int = inspect p -> int {\n"
        "    is (a, b) if a > b = a - b;\n"
        "    is (a, b) = a + b;\n"
        "};\n"
        "main: () = {\n"
        "    shapes: std::vector<Shape> = (Shape::Circle(2.0), Shape::Circle(0.5),"
        " Shape::Rect(2.0, 3.0), Shape::Empty());\n"
        "    for shapes do (s) { std::cout << describe(s) << \" \" << kind(s) << \"\\n\"; }\n"
        "    std::cout << name(Color::red) << name(Color::green) << sum(std::pair(3, 1))"
        " << sum(std::pair(1, 3)) << \"\\n\";\n"
        "}\n",
        patterns_options());
    for (const auto& diagnostic : result.diagnostics) INFO(diagnostic.message);
    INFO(result.cpp1);
    REQUIRE_FALSE(result.has_errors());
    CHECK(compile_and_run(result.cpp1, "patterns") ==
          "big circle 2.000000 1\ncircle 0.500000 1\nrect 2.000000 3.000000 1\nempty 0\n"
          "redgreen24\n");
}

TEST_CASE("patterns require every case or a wildcard", "[experiments][patterns]") {
    const auto result = cppfrontier::test::translate_typed(
        std::string{types_source} +
        "f: (s: Shape) -> int = inspect s -> int {\n"
        "    is Shape::Circle(r) if r > 1.0 = 2;\n"
        "    is Shape::Circle = 1;\n"
        "};\n"
        "g: (c: Color) -> int = inspect c -> int { is (Color::red) = 1; };\n"
        "h: (x: int) -> int = inspect x -> int { is 1 = 1; };\n"
        "main: () = {\n"
        "    s := Shape::Empty();\n"
        "    _ = inspect s -> int { is Shape::Empty = 0; };\n"
        "    t: Shape = Shape::Empty();\n"
        "    _ = inspect t -> int { is Shape::Empty = 0; is Shape::Circle | Shape::Rect = 1; };\n"
        "}\n",
        patterns_options());
    for (const auto& diagnostic : result.diagnostics) INFO(diagnostic.message);
    REQUIRE(result.diagnostics.size() == 4);
    const auto* shape = find_diagnostic(result, "inspect-not-exhaustive");
    REQUIRE(shape != nullptr);
    CHECK(shape->span.begin.line == 7);
    CHECK(shape->message ==
          "inspect of 'Shape' does not cover Shape::Rect, Shape::Empty - add alternatives or 'is _'");
    CHECK(result.diagnostics[1].code == "inspect-not-exhaustive");
    CHECK(result.diagnostics[1].span.begin.line == 11);
    CHECK(result.diagnostics[1].message ==
          "inspect of 'Color' does not cover Color::green - add alternatives or 'is _'");
    // A subject whose type is not a sum type, or is deduced, needs `is _` as before.
    CHECK(result.diagnostics[2].code == "invalid-inspect");
    CHECK(result.diagnostics[2].span.begin.line == 12);
    CHECK(result.diagnostics[3].code == "invalid-inspect");
    CHECK(result.diagnostics[3].span.begin.line == 15);
    CHECK(result.diagnostics[3].message ==
          "an inspect expression must have an `is _` match-anything wildcard alternative");
}

TEST_CASE("a value written as a type-id after is is pointed to its value form",
          "[experiments][patterns][hunt]") {
    for (const auto& options : {adt_options(), patterns_options()}) {
        const auto result = cppfrontier::translator{}.translate_source(
            std::string{types_source} +
            "pred: (c: Color) -> bool = true;\n"
            "g: (c: Color, d: Color) -> int = inspect c -> int {\n"
            "    is Color::red = 1; is (Color::green) = 2; is d = 3; is pred = 4; is _ = 0;\n"
            "};\n"
            "h: (c: Color, d: Color) -> bool = c is d || c is Color || c is (d);\n",
            options);
        auto found = std::vector<std::string>{};
        for (const auto& value : result.diagnostics) {
            CHECK(value.code == "value-after-is");
            found.push_back(value.message);
        }
        CHECK(found == std::vector<std::string>{
            "'Color::red' is a value, but a name after 'is' is a type - write 'is (Color::red)' "
            "to test against it",
            "'d' is a value, but a name after 'is' is a type - write 'is (d)' to test against it",
            "'pred' is a function, but a name after 'is' is a type - write 'is (pred)' to test "
            "against it",
            "'d' is a value, but a name after 'is' is a type - write 'is (d)' to test against it"});
    }
}

TEST_CASE("patterns are rejected and inspect is unchanged without the experiment",
          "[experiments][patterns]") {
    const auto plain = std::string{types_source} +
        "f: (s: Shape) -> int = inspect s -> int {\n"
        "    is Shape::Circle = 1;\n"
        "    is _ = 0;\n"
        "};\n";
    const auto off = cppfrontier::translator{}.translate_source(plain, adt_options());
    const auto on = cppfrontier::translator{}.translate_source(plain, patterns_options());
    REQUIRE_FALSE(off.has_errors());
    REQUIRE_FALSE(on.has_errors());
    CHECK(off.cpp1.find("\n    static_assert(requires { int{0}; }") != std::string::npos);
    CHECK(off.cpp1.find("std::terminate") == std::string::npos);
    CHECK(on.cpp1 == off.cpp1);

    for (const auto* alternative : {"is Shape::Circle(r) = r;", "is Shape::Circle | Shape::Empty = 1.0;",
                                    "is Shape::Circle as c = c.r;", "is Shape::Circle if true = 1.0;",
                                    "is (a, b) if a > b = 1.0;"}) {
        CAPTURE(alternative);
        const auto result = cppfrontier::translator{}.translate_source(
            std::string{types_source} + "f: (s: Shape) -> double = inspect s -> double {\n    " +
            alternative + "\n    is _ = 0.0;\n};\n", adt_options());
        const auto* found = find_diagnostic(result, "invalid-inspect");
        REQUIRE(found != nullptr);
        CHECK(found->span.begin.line == 8);
        CHECK(found->message == "destructuring, alternatives, bindings and guards in an inspect "
                                "alternative require '-experiment=patterns'");
    }
    const auto missing = cppfrontier::translator{}.translate_source(
        std::string{types_source} +
        "f: (s: Shape) -> int = inspect s -> int { is Shape::Circle = 1; };\n", adt_options());
    REQUIRE(find_diagnostic(missing, "invalid-inspect") != nullptr);
    CHECK(find_diagnostic(missing, "invalid-inspect")->message ==
          "an inspect expression must have an `is _` match-anything wildcard alternative");
}

TEST_CASE("patterns need a wildcard wherever an inspect may match nothing",
          "[experiments][patterns]") {
    const auto result = cppfrontier::test::translate_typed(
        std::string{types_source} +
        "Flags: @flag_enum<u8> type = { a; b; }\n"
        "f: (x: int) pre(inspect x -> bool { is (1) = true; }) = { }\n"
        "g: (x: int, y: int = inspect x -> int { is (1) = 1; }) -> int = y;\n"
        "h: (x: int) -> int = inspect x -> int { is _ if x > 5 = 1; };\n"
        "i: (p: std::pair<int, int>) -> int = inspect p -> int { is (a, b) if a > b = 1; };\n"
        "j: (x: Flags) -> int = inspect x -> int {\n"
        "    is (Flags::a) = 1; is (Flags::b) = 2; is (Flags::none) = 0;\n"
        "};\n"
        "k: (s: Shape) -> int = inspect s -> int {\n"
        "    is Shape::Circle | Shape::Rect = 1; is Shape::Empty if true = 0;\n"
        "};\n",
        patterns_options());
    for (const auto& diagnostic : result.diagnostics) INFO(diagnostic.message);
    REQUIRE(result.diagnostics.size() == 6);
    for (auto index = std::size_t{0}; index < 5; ++index) {
        CAPTURE(index);
        CHECK(result.diagnostics[index].code == "invalid-inspect");
        CHECK(result.diagnostics[index].span.begin.line == 8 + index);
    }
    // A guarded case is not covered.
    CHECK(result.diagnostics[5].code == "inspect-not-exhaustive");
    CHECK(result.diagnostics[5].span.begin.line == 15);
    CHECK(result.diagnostics[5].message ==
          "inspect of 'Shape' does not cover Shape::Empty - add alternatives or 'is _'");
}

TEST_CASE("patterns prove an inspect exhaustive wherever it appears", "[experiments][patterns]") {
    const auto result = cppfrontier::test::translate_typed(
        "E: @enum type = { a; b; }\n"
        "N: namespace = {\n"
        "    f: (x: E) -> int = inspect x -> int { is (E::a) = 1; is (E::b) = 2; };\n"
        "}\n"
        "g: (x: E) -> int pre(inspect x -> bool { is (E::a) | (E::b) = true; }) = {\n"
        "    l := :(y: E) -> int = inspect y -> int { is (E::a) | (E::b) = 3; };\n"
        "    return l(x);\n"
        "}\n"
        "h: (x: int) -> int = inspect x -> int { is _ as v = v; };\n"
        "i: (p: std::pair<int, int>) -> int = inspect p -> int { is (a, b) as q = a + b; };\n",
        patterns_options());
    for (const auto& diagnostic : result.diagnostics) INFO(diagnostic.message);
    CHECK(result.diagnostics.empty());
}

TEST_CASE("patterns bindings hide outer names", "[experiments][patterns]") {
    auto options = patterns_options();
    REQUIRE(options.experiments.enable("use-after-move"));
    REQUIRE(options.experiments.enable("checked-arithmetic"));
    const auto result = cppfrontier::test::translate_typed(
        "main: () = {\n"
        "    p: std::pair<std::string, int> = (\"hello\", 1);\n"
        "    a: std::string;\n"
        "    b: std::string = \"x\";\n"
        "    c := (move b);\n"
        "    r := inspect p -> std::string { is (a, b) = a; };\n"
        "    a = r;\n"
        "    i: int = 1;\n"
        "    d: std::pair<double, double> = (0.5, 0.25);\n"
        "    s := inspect d -> double { is (i, _) if i - 1.0 < 0.0 = i - 1.0; is _ as i = 0.0; };\n"
        "}\n",
        options);
    for (const auto& diagnostic : result.diagnostics) INFO(diagnostic.message);
    CHECK_FALSE(result.has_errors());
}

TEST_CASE("@print prints beside an exhaustive inspect without a wildcard",
          "[experiment][patterns][hunt]") {
    const auto source = std::string{
        "V: @print type = { x: int = 0; }\n"
        "E: @enum type = { a; b; }\n"
        "f: (e: E) -> int = inspect e -> int { is (E::a) = 1; is (E::b) = 2; };\n"};
    const auto result = cppfrontier::translator{}.translate_source(source, patterns_options());
    REQUIRE_FALSE(result.has_errors());
    CHECK(result.printed.find("V:/* @print */ type =") != std::string::npos);
}

TEST_CASE("patterns prove an inspect of this exhaustive in a type with constructors",
          "[experiment][patterns][hunt]") {
    const auto source = std::string{
        "ev: @adt @value type = {\n"
        "    a: (v: int);\n"
        "    b: ();\n"
        "    get: (this) -> int = inspect this -> int { is ev::a(v) = v; is ev::b = 0; };\n"
        "}\n"
        "light: @enum type = {\n"
        "    red; green;\n"
        "    go: (this) -> bool = inspect this -> bool { is (light::red) = false; is (light::green) = true; };\n"
        "}\n"};
    const auto result = cppfrontier::test::translate_typed(source, patterns_options());
    CHECK(result.diagnostics.empty());
}

TEST_CASE("an inspect of a subject declared with an alias of a sum type can be exhaustive",
          "[experiment][patterns][hunt]") {
    const auto result = cppfrontier::test::translate_typed(
        std::string{types_source} +
        "N: namespace = { C: type == Color; }\n"
        "S: type == Shape;\n"
        "f: (c: N::C) -> int = inspect c -> int { is (Color::red) = 1; is (Color::green) = 2; };\n"
        "g: (s: S) -> int = inspect s -> int { is Shape::Empty = 0; };\n",
        patterns_options());
    for (const auto& diagnostic : result.diagnostics) INFO(diagnostic.message);
    REQUIRE(result.diagnostics.size() == 1);
    CHECK(result.diagnostics[0].code == "inspect-not-exhaustive");
    CHECK(result.diagnostics[0].span.begin.line == 10);
    CHECK(result.diagnostics[0].message ==
          "inspect of 'Shape' does not cover Shape::Circle, Shape::Rect - add alternatives or 'is _'");
}

TEST_CASE("a type subject's alternative tests every pattern and binds nothing",
          "[experiment][patterns][hunt]") {
    auto options = patterns_options();
    REQUIRE(options.experiments.enable("condition-bindings"));
    const auto source = [](std::string_view body) {
        return "#include <utility>\nf: <T> () -> int = " + std::string{body} + (body[0] == '{' ? "\n" : ";\n");
    };
    for (const auto* body : {"inspect T -> int { is int | (1) = 1; is _ = 2; }",
                             "inspect T -> int { is int as v = 1; is _ = 2; }",
                             "inspect T -> int { is _ as v = 1; }",
                             "inspect T -> int { is (a, b) = 1; is _ = 2; }",
                             "inspect T -> int { is std::pair(a, _) = 1; is _ = 2; }",
                             "{ if T is std::pair as v { return 1; } return 0; }"}) {
        INFO(body);
        const auto result = cppfrontier::translator{}.translate_source(source(body), options);
        REQUIRE(result.diagnostics.size() == 1);
        CHECK(result.diagnostics[0].code == "type-subject-value");
    }
    for (const auto* body : {"inspect T -> int { is int | long = 1; is _ if true = 2; is _ = 3; }",
                             "{ x: T = (); if x is int as v { return v; } return 0; }"}) {
        INFO(body);
        CHECK_FALSE(cppfrontier::translator{}.translate_source(source(body), options).has_errors());
    }
}

TEST_CASE("an inspect of a name an enclosing alternative binds needs a wildcard",
          "[experiment][patterns][hunt]") {
    const auto source = [](const std::string& outer) {
        return std::string{types_source} +
            "f: (v: std::pair<int, int>, k: Color) -> int = inspect v -> int {\n"
            "    " + outer + " = inspect (k) -> int { is (Color::red) = 1; is (Color::green) = 2; };\n"
            "    is _ = 0;\n"
            "};\n";
    };
    for (const auto* outer : {"is std::pair<int, int> as k", "is (k, _)", "is (_, k) if k > 0",
                              "is std::pair<int, int>(k, j)"}) {
        INFO(outer);
        const auto result = cppfrontier::translator{}.translate_source(source(outer),
                                                                      patterns_options());
        REQUIRE(result.diagnostics.size() == 1);
        CHECK(result.diagnostics[0].code == "invalid-inspect");
        CHECK(result.diagnostics[0].span.begin.line == 8);
        CHECK(result.diagnostics[0].message.ends_with(
            "'k' is bound by an enclosing alternative, so it is not declared with an @adt or "
            "@enum type"));
    }
    // A binding of another name, and the alternative's pattern, keep the outer `k`.
    for (const auto* outer : {"is std::pair<int, int> as j", "is (j, _)"}) {
        INFO(outer);
        CHECK(cppfrontier::translator{}.translate_source(source(outer), patterns_options())
                  .diagnostics.empty());
    }
}

TEST_CASE("an inspect of a name a for-comprehension binds needs a wildcard",
          "[experiment][patterns][hunt]") {
    auto options = patterns_options();
    REQUIRE(options.experiments.enable("comprehension"));
    const auto source = [](const std::string& generators) {
        return std::string{types_source} + "f: (k: Color, xs: std::vector<int>) -> int = {\n"
            "    v := " + generators + " yield inspect k -> int { is (Color::red) = 1; is (Color::green) = 2; };\n"
            "    return v.front();\n}\n";
    };
    for (const auto* generators : {"for xs do (k)", "for xs do (k) if k > 0",
                                   "for xs do (k) for xs do (j)"}) {
        INFO(generators);
        const auto result = cppfrontier::translator{}.translate_source(source(generators), options);
        REQUIRE(result.diagnostics.size() == 1);
        CHECK(result.diagnostics[0].message.ends_with(
            "'k' is bound by a for-comprehension, so it is not declared with an @adt or @enum type"));
    }
    // A generator of another name keeps the parameter `k`.
    CHECK(cppfrontier::translator{}.translate_source(source("for xs do (j)"), options)
              .diagnostics.empty());
}

TEST_CASE("a list pattern is a tuple pattern, which lists names and '_'",
          "[experiment][patterns][hunt]") {
    const auto source = [](std::string_view alternative) {
        return "#include <utility>\nf: (p: std::pair<int, int>, b: int) -> int = inspect p -> int {\n"
               "    " + std::string{alternative} + "\n    is _ = 0;\n};\n";
    };
    const auto only = [&](std::string_view alternative,
                          const cppfrontier::translation_options& options) {
        const auto result = cppfrontier::translator{}.translate_source(source(alternative), options);
        REQUIRE(result.diagnostics.size() == 1);
        return result.diagnostics[0];
    };
    for (const auto* alternative : {"is (1, 2) = 1;", "is (p.first, b) = 1;"}) {
        INFO(alternative);
        CHECK(only(alternative, patterns_options()).message ==
              "a destructuring lists names and '_', as in 'is T(a, _)'");
    }
    CHECK(only("is int | (1, b) = 1;", patterns_options()).message ==
          "a destructuring cannot be combined with '|' patterns");
    CHECK(only("is (a, b) if (a, b) = 1;", patterns_options()).code == "comma-operator");
    // Without the experiment a tuple pattern is one of its forms.
    for (const auto* alternative : {"is (a, b) = 1;", "is (a, _) = 1;", "is (1, 2) = 1;"}) {
        INFO(alternative);
        CHECK(only(alternative, adt_options()).message ==
              "destructuring, alternatives, bindings and guards in an inspect alternative "
              "require '-experiment=patterns'");
    }
    for (const auto* alternative : {"is (a, b) = 1;", "is (a, _) = 1;"}) {
        CHECK(cppfrontier::translator{}.translate_source(source(alternative), patterns_options())
                  .diagnostics.empty());
    }
}

TEST_CASE("an alternative's invalid value is reported at the value, as without the experiment",
          "[experiment][patterns][hunt]") {
    const auto source = [](std::string_view value) {
        return "f: (x: int) -> int = inspect x -> int {\n    is 1 = 2;\n    is _ = " +
               std::string{value} + ";\n};\n";
    };
    for (const auto* value : {"throw(1)", "1 +", "try 3"}) {
        INFO(value);
        const auto plain = cppfrontier::translator{}.translate_source(source(value), adt_options());
        const auto result =
            cppfrontier::translator{}.translate_source(source(value), patterns_options());
        REQUIRE(plain.diagnostics.size() == 1);
        REQUIRE(result.diagnostics.size() == 1);
        CHECK(result.diagnostics[0].code == plain.diagnostics[0].code);
        CHECK(result.diagnostics[0].span.begin.column == plain.diagnostics[0].span.begin.column);
    }
}

TEST_CASE("a binding 'as _' in an inspect pattern is not a deduced conversion type",
          "[experiments][patterns][hunt]") {
    const auto result = cppfrontier::translator{}.translate_source(
        "f: (v: std::variant<int, long>) -> int = inspect v -> int {\n"
        "    is int | long as _ = 1; is _ = 0; };\n",
        patterns_options());
    for (const auto& issue : result.diagnostics) UNSCOPED_INFO(issue.code << ": " << issue.message);
    CHECK_FALSE(result.has_errors());
}

TEST_CASE("an inspect with a syntax error in an alternative is not reported as missing 'is _'",
          "[experiments][patterns][recovery][hunt]") {
    const auto result = cppfrontier::translator{}.translate_source(
        "Tree: @adt type = {\n    Leaf: (v: int);\n    Node: (l: int, r: int);\n}\n"
        "sum: (t: Tree) -> int = inspect t -> int {\n    is Tree::Leaf(v) = v;\n"
        "    is Tree::Node(l, r) = l + (*);\n};\n",
        patterns_options());
    for (const auto& issue : result.diagnostics) UNSCOPED_INFO(issue.message);
    REQUIRE(result.diagnostics.size() == 1);
    CHECK(result.diagnostics.front().span.begin.line == 7);
}

TEST_CASE("patterns: an alternative naming the sum type itself covers every case",
          "[experiments][patterns][hunt]") {
    const auto result = cppfrontier::test::translate_typed(
        "E: @adt type = { A: (x: int); B: (); }\n"
        "Light: @enum type = { red; green; }\n"
        "f: (e: E) -> int = inspect e -> int { is E::A = 1; is E = 2; };\n"
        "g: (l: Light) -> int = inspect l -> int { is (Light::red) = 1; is Light = 2; };\n"
        "h: (e: E) -> int = inspect e -> int { is E::A = 1; };\n",
        patterns_options());
    for (const auto& diagnostic : result.diagnostics) INFO(diagnostic.message);
    REQUIRE(result.diagnostics.size() == 1);
    CHECK(result.diagnostics[0].code == "inspect-not-exhaustive");
    CHECK(result.diagnostics[0].span.begin.line == 5);
}

TEST_CASE("patterns: an inspect of a capture of a sum type may list every case",
          "[experiments][patterns][hunt]") {
    const auto result = cppfrontier::test::translate_typed(
        "E: @adt type = { A: (x: int); B: (); }\n"
        "main: () = {\n"
        "    e: E = E::A(5);\n"
        "    m := :() -> int = inspect e$ -> int { is E::A(x) = x; is E::B = 0; };\n"
        "    n := :() -> int = inspect (e$) -> int { is E::A = 1; is E::B = 0; };\n"
        "    k := :() -> int = inspect e$ -> int { is E::A = 1; };\n"
        "    _ = m() + n() + k();\n"
        "}\n",
        patterns_options());
    for (const auto& diagnostic : result.diagnostics) INFO(diagnostic.message);
    REQUIRE(result.diagnostics.size() == 1);
    CHECK(result.diagnostics[0].code == "inspect-not-exhaustive");
    CHECK(result.diagnostics[0].span.begin.line == 6);
}

TEST_CASE("patterns: a const type alternative covers as the type does",
          "[experiments][patterns][hunt]") {
    const auto result = cppfrontier::test::translate_typed(
        "E: @adt type = { A: (x: int); B: (); }\n"
        "Light: @enum type = { red; green; }\n"
        "f: (e: E) -> int = inspect e -> int { is E::A = 1; is const E = 2; };\n"
        "g: (e: E) -> int = inspect e -> int { is const E::A = 1; is const E::B = 2; };\n"
        "h: (l: Light) -> int = inspect l -> int { is (Light::red) = 1; is const Light = 2; };\n"
        "k: (e: E) -> int = inspect e -> int { is const E::A = 1; };\n",
        patterns_options());
    for (const auto& diagnostic : result.diagnostics) INFO(diagnostic.message);
    REQUIRE(result.diagnostics.size() == 1);
    CHECK(result.diagnostics[0].code == "inspect-not-exhaustive");
    CHECK(result.diagnostics[0].span.begin.line == 6);
}

TEST_CASE("a tuple pattern and a destructuring of other than names share one message",
          "[experiments][patterns][hunt]") {
    const auto messages = [](const std::string& alternative, bool patterns) {
        auto result = std::vector<std::string>{};
        const auto translated = cppfrontier::translator{}.translate_source(
            "f: (p: std::pair<int, int>) -> int = inspect p -> int { " + alternative +
                " is _ = 0; };\nmain: () = { }\n",
            patterns ? patterns_options() : cppfrontier::translation_options{});
        for (const auto& diagnostic : translated.diagnostics) {
            result.push_back(diagnostic.message);
        }
        return result;
    };
    const auto names = std::vector<std::string>{
        "a destructuring lists names and '_', as in 'is T(a, _)'"};
    CHECK(messages("is (a, 1) = a;", true) == names);
    CHECK(messages("is std::pair<int, int>(a, (b, c)) = a;", true) == names);
    CHECK(messages("is (a, _) = a;", true).empty());
    CHECK(messages("is (a, 1) = a;", false) ==
          std::vector<std::string>{"destructuring, alternatives, bindings and guards in an "
                                   "inspect alternative require '-experiment=patterns'"});
}

TEST_CASE("a destructuring after '|' is reported as one", "[experiments][patterns][hunt]") {
    const auto result = cppfrontier::translator{}.translate_source(
        "A: type = { public a: int = 1; }\nB: type = { public a: int = 2; }\n"
        "main: () = {\n    v: std::variant<A, B> = A();\n"
        "    x := inspect v -> int { is A | B(a) = a; is _ = 0; };\n}\n",
        patterns_options());
    REQUIRE(result.diagnostics.size() == 1);
    CHECK(result.diagnostics.front().message ==
          "a destructuring cannot be combined with '|' patterns");
}

TEST_CASE("a pattern that does not begin like one is reported as such without the experiment",
          "[experiment][patterns][hunt]") {
    const auto source = std::string{"f: (y: int) -> int = inspect y -> int {\n"
                                    "    is :(x) -> bool = x > 3; = 1;\n"
                                    "    is _ = 0;\n"
                                    "};\n"};
    for (const auto& options : {cppfrontier::translation_options{}, patterns_options()}) {
        const auto result = cppfrontier::translator{}.translate_source(source, options);
        REQUIRE(result.diagnostics.size() == 1);
        CHECK(result.diagnostics.front().span.begin.line == 2);
        CHECK(result.diagnostics.front().span.begin.column == 8);
        CHECK(result.diagnostics.front().message ==
              "':' does not begin a pattern - a pattern is a type-id or a value, and a value "
              "other than a literal is parenthesized, as 'is (x + 1)'");
    }
}

TEST_CASE("an inspect covered by tuple patterns takes its subject apart, or does not compile",
          "[experiment][patterns][hunt]") {
    const auto source = [](std::string_view call) {
        return "#include <utility>\n"
               "sum: <T> (t: T) -> int = inspect t -> int {\n"
               "    is (a, b) = a + b;\n"
               "    is (a, b, c) = a + b + c;\n"
               "};\n"
               "main: () = { std::cout << sum(std::pair(1, 2)) << sum(std::tuple(1, 2, 3))" +
            std::string{call} + "; }\n";
    };
    const auto run = [&](std::string_view call) {
        const auto result = cppfrontier::translator{}.translate_source(source(call),
                                                                       patterns_options());
        REQUIRE_FALSE(result.has_errors());
        return compile_and_run(result.cpp1, "patterns-tuple-coverage");
    };
    CHECK(run("") == "36");
    const auto failed = run(" << sum(5)");
    CHECK(failed.starts_with("compile failed: "));
    CHECK(failed.find("no tuple pattern of this inspect takes the subject apart") !=
          std::string::npos);
}

TEST_CASE("outside a template, a tuple pattern whose subject cannot be taken apart is invalid-inspect",
          "[experiments][patterns]") {
    const auto diagnostics = cppfrontier::test::compile_phrased(
        "#include <variant>\n"
        "f: (v: std::variant<int, double>) -> int = inspect v -> int {\n"
        "    is (x, y) = 1;\n"
        "    is _ = 0;\n"
        "};\n"
        "main: () = { std::cout << f(1); }\n",
        patterns_options()).diagnostics;
    REQUIRE(diagnostics.size() == 1);
    CHECK(diagnostics.front().code == "invalid-inspect");
    CHECK(diagnostics.front().span.begin.line == 3);
    CHECK(diagnostics.front().message ==
          "the tuple pattern '(x, y)' cannot take apart the subject, of type 'std::variant<int, double>', which is "
          "not a tuple-like type, an array or an aggregate of 2 elements");
}

TEST_CASE("an alternative's binding hides an outer name of the same name in its value",
          "[experiment][patterns][hunt]") {
    // The capture `m$` is of the binding, not the last use of the local `m`.
    const auto captured = cppfrontier::translator{}.translate_source(
        "f: (x: std::variant<int, std::string>) -> int = {\n"
        "    m := 5;\n"
        "    return inspect x -> int { is int as m = :() -> int = m$ + 1;(); is _ = 0; };\n"
        "}\n", patterns_options());
    REQUIRE(captured.diagnostics.empty());
    INFO(captured.cpp1);
    CHECK(captured.cpp1.find("[_0 = m]") != std::string::npos);
    // A function expression that names the binding without capturing it is reported.
    const auto uncaptured = cppfrontier::translator{}.translate_source(
        "f: (x: std::variant<int, std::string>) -> int =\n"
        "    inspect x -> int { is int as k = :() -> int = k;(); is _ = 0; };\n",
        patterns_options());
    REQUIRE(uncaptured.diagnostics.size() == 1);
    CHECK(uncaptured.diagnostics[0].message.starts_with(
        "'k' is declared outside this function expression, which does not capture it"));
}
