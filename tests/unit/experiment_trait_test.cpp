#include <catch2/catch_all.hpp>
#include <cppfrontier/translator.hpp>

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

#include "test_support.hpp"

namespace {

auto translate(const std::string& source, bool enabled = true)
    -> cppfrontier::translation_result {
    auto options = cppfrontier::translation_options{};
    if (enabled) REQUIRE(options.experiments.enable("trait"));
    return cppfrontier::translator{}.translate_source(source, options);
}

auto has_diagnostic(const cppfrontier::translation_result& result, std::string_view code,
                    std::uint32_t line) -> bool {
    return std::any_of(result.diagnostics.begin(), result.diagnostics.end(),
        [&](const auto& issue) { return issue.code == code && issue.span.begin.line == line; });
}

// Compiles `cpp1` with g++ and, when `run`, runs it; the output is the
// compiler's, or the program's when it compiled.
auto compile(const std::string& cpp1, std::string_view name, bool run)
    -> test_support::process_result {
    const auto scratch = test_support::scratch_dir("cppfrontier-trait");
    const auto source_path = scratch / (std::string{name} + ".cpp");
    const auto executable_path = scratch / name;
    test_support::write_file(source_path, cpp1);
    auto arguments = std::vector<std::string>{CPPFRONTIER_GXX, "-std=c++23", "-I",
                                              CPPFRONTIER_RUNTIME_INCLUDE};
    if (run) arguments.insert(arguments.end(), {"-o", executable_path.string()});
    else arguments.push_back("-fsyntax-only");
    arguments.push_back(source_path.string());
    const auto compiled = test_support::run_process(arguments, scratch, std::chrono::seconds{90});
    if (!run || compiled.timed_out || compiled.exit_status != 0) return compiled;
    return test_support::run_process({executable_path.string()}, scratch,
                                     std::chrono::seconds{10});
}

const auto shapes_source = std::string{
    "#include <iostream>\n"
    "Shape: @trait type = {\n"
    "    area: (this) -> double;\n"
    "    name: (this) -> std::string;\n"
    "    scale: (inout this, k: double);\n"
    "}\n"
    "Circle: @impl<Shape> @value type = {\n"
    "    r: double = 0;\n"
    "    operator=: (out this, r_: double) = { r = r_; }\n"
    "    area: (this) -> double = 3.0 * r * r;\n"
    "    name: (this) -> std::string = \"circle\";\n"
    "    scale: (inout this, k: double) = { r *= k; }\n"
    "}\n"
    "Square: @value type = {\n"
    "    s: double = 0;\n"
    "    operator=: (out this, s_: double) = { s = s_; }\n"
    "    area: (this) -> double = s * s;\n"
    "    name: (this) -> std::string = \"square\";\n"
    "    scale: (inout this, k: double) = { s *= k; }\n"
    "}\n"
    "Square_is_Shape: @impl<Shape, Square> type = { }\n"
    "describe: <T: Shape> (x: T) -> std::string = x.name() + \" \" + std::to_string(x.area());\n"
    "main: () = {\n"
    "    shapes: std::vector<dyn_Shape> = (Circle(1.0), Square(2.0));\n"
    "    for shapes do (inout s) { s.scale(2.0); }\n"
    "    copy_of_first: dyn_Shape = shapes[0];\n"
    "    for shapes do (s) { std::cout << describe(s) << \"\\n\"; }\n"
    "    std::cout << copy_of_first.name() << \" \" << copy_of_first.area() << \"\\n\";\n"
    "}\n"};

}

TEST_CASE("@trait generates a concept, an archetype and a dyn type", "[experiments][trait]") {
    const auto result = translate(shapes_source);
    INFO(result.cpp1);
    REQUIRE_FALSE(result.has_errors());
    const auto& cpp1 = result.cpp1;
    // The concept follows the type forward declarations.
    const auto concept_at = cpp1.find("\n#line 2 \"input.cpp2\"\n"
                                      "template<typename __cpp2_T> concept Shape = "
                                      "Shape_implemented<__cpp2_T> && "
                                      "Shape_calls<__cpp2_T>::__cpp2_satisfied();\n");
    CHECK(concept_at != std::string::npos);
    CHECK(cpp1.find("template<typename __cpp2_T> struct Shape_calls;\n") < concept_at);
    // Each function is a member, or a function of the `@impl<Shape, T>`.
    CHECK(cpp1.find("requires (__cpp2_T const& __cpp2_self) { "
                    "{ __cpp2_self.area() } -> std::convertible_to<double>; }")
          != std::string::npos);
    CHECK(cpp1.find("requires (__cpp2_T& __cpp2_self, double const& __cpp2_arg0) { "
                    "__cpp2_self.scale(__cpp2_arg0); }") != std::string::npos);
    CHECK(cpp1.find("{ decltype(__cpp2_implements(__cpp2_trait, __cpp2_type, 0))::type::area(__cpp2_self) }")
          != std::string::npos);
    // The implementations are declared before the code that looks for them.
    const auto calls = cpp1.find("template<typename __cpp2_T> struct Shape_calls {");
    const auto implements = cpp1.find("-> std::type_identity<Square_is_Shape>;");
    REQUIRE(calls != std::string::npos);
    REQUIRE(implements != std::string::npos);
    CHECK(implements < calls);
    CHECK(cpp1.find("template<typename...> [[maybe_unused]] friend auto __cpp2_implements(::Shape_archetype const*, Circle const*, cpp2::impl::implementation<\"::Circle\">) -> std::type_identity<Circle> { return {}; }")
          != std::string::npos);
    CHECK(cpp1.find("struct Shape_archetype {\n#line 2\n[[nodiscard]] auto area() const& -> double;")
          != std::string::npos);
    CHECK(cpp1.find("template<Shape __cpp2_T> struct __cpp2_model : public __cpp2_interface {")
          != std::string::npos);
    CHECK(cpp1.find("[[nodiscard]] virtual auto area() const -> double = 0;") != std::string::npos);
    CHECK(cpp1.find("auto dyn_Shape::__cpp2_model<__cpp2_T>::area() const -> double "
                    "{ return ::Shape_calls<__cpp2_T>::__cpp2_call_0(__cpp2_value); }") != std::string::npos);
    CHECK(cpp1.find("dyn_Shape::dyn_Shape([[maybe_unused]] dyn_Shape const& that) : "
                    "__cpp2_self(cpp2::impl::braced<std::unique_ptr<__cpp2_interface>>(CPP2_UFCS(__cpp2_clone)(") != std::string::npos);
    CHECK(cpp1.find("auto dyn_Shape::area() const& -> double "
                    "{ return std::as_const(*cpp2::impl::assert_not_null(__cpp2_self)).area(); }")
          != std::string::npos);
    // The trait is not a Cpp1 type.
    CHECK(cpp1.find("struct Shape;") == std::string::npos);
    CHECK(cpp1.find("struct Shape {") == std::string::npos);
}

TEST_CASE("@impl emits a static_assert after every definition", "[experiments][trait]") {
    const auto result = translate(shapes_source);
    INFO(result.cpp1);
    REQUIRE_FALSE(result.has_errors());
    const auto& cpp1 = result.cpp1;
    const auto main = cpp1.find("auto main() -> int  {");
    const auto circle_check =
        cpp1.find("static_assert(::Shape_calls<::Circle>::__cpp2_has_0(), "
                  "\"'Circle' does not have the function 'area' of the trait 'Shape'\");");
    const auto square_check =
        cpp1.find("static_assert(::Shape_calls<::Square_is_Shape::__cpp2_type>::__cpp2_has_0(), "
                  "\"'Square' does not have the function 'area' of the trait 'Shape'\");");
    REQUIRE(main != std::string::npos);
    REQUIRE(circle_check != std::string::npos);
    REQUIRE(square_check != std::string::npos);
    CHECK(main < circle_check);
    CHECK(circle_check < square_check);
    // The external form names the type it implements the trait for, so that
    // the type is looked up in its scope.
    CHECK(cpp1.find("using __cpp2_type = Square;\n#line") != std::string::npos);
}

TEST_CASE("a trait-constrained function template is checked against the archetype",
          "[experiments][trait]") {
    const auto result = translate(shapes_source);
    INFO(result.cpp1);
    REQUIRE_FALSE(result.has_errors());
    const auto definition = result.cpp1.find("auto describe(T const& x) -> std::string { return");
    const auto check = result.cpp1.find(
        "static_assert((static_cast<void>(&describe<::Shape_archetype>), true), "
        "\"the body of describe is checked against Shape_archetype\");");
    REQUIRE(definition != std::string::npos);
    REQUIRE(check != std::string::npos);
    CHECK(definition < check);

    SECTION("a function with other template parameters, a requires clause, or overloads is not checked") {
        const auto other = translate(
            "Shape: @trait type = { area: (this) -> double; }\n"
            "f: <T: Shape, U> (x: T, y: U) -> double = x.area();\n"
            "g: <T: Shape> (x: T) -> double requires (sizeof(T) > 1) = x.area();\n"
            "h: <T: Shape> (x: T) -> double = x.area();\n"
            "h: <T: Shape> (x: T, y: int) -> double = x.area() + y;\n"
            "k: <T: Shape> (x: T, y) -> double = x.area();\n");
        INFO(other.cpp1);
        REQUIRE_FALSE(other.has_errors());
        CHECK(other.cpp1.find("static_assert((static_cast<void>") == std::string::npos);
    }
}

TEST_CASE("an associated type names that of the implementing type", "[experiments][trait]") {
    const auto result = translate(
        "geo: namespace = {\n"
        "    Iterator: @trait type = {\n"
        "        Item: type;\n"
        "        next: (inout this) -> std::optional<Item>;\n"
        "    }\n"
        "    Source: @trait type = { Iter: Iterator; Size: std::integral; iterate: (this) -> Iter; }\n"
        "}\n"
        "Ones: @impl<geo::Iterator> @basic_value type = {\n"
        "    Item: type == int;\n"
        "    next: (inout this) -> std::optional<int> = 1;\n"
        "}\n"
        "f: <S: geo::Source> (s: S) -> std::vector<S::Iter::Item> = {\n"
        "    i: S::Iter = s.iterate();\n"
        "    x := S::Size(1);\n"
        "    y := S::Iter::Item::max();\n"
        "    return ();\n"
        "}\n"
        "g: <T> (x: T) -> T::Item = x.a;\n"
        "d: (x: geo::dyn_Iterator<int>) = { }\n"
        "main: () = { }\n");
    INFO(result.cpp1);
    REQUIRE_FALSE(result.has_errors());
    for (const auto* expected : {
             "auto f(S const& s) -> std::vector<::geo::Iterator_Item<::geo::Source_Iter<S>>>;",
             "    ::geo::Source_Iter<S> i {",
             "auto x = ::geo::Source_Size<S>(1);",
             "auto y = ::geo::Iterator_Item<::geo::Source_Iter<S>>::max();",
             "auto g(T const& x) -> typename T::Item;",
             "__cpp2_bound_Iter() -> bool { return ::geo::Iterator_implemented<Iter>; }",
             "__cpp2_bound_Size() -> bool { return std::integral<Size>; }",
             "template<typename __cpp2_Item> struct dyn_Iterator {"}) {
        INFO(expected);
        CHECK(result.cpp1.find(expected) != std::string::npos);
    }
    // No archetype satisfies 'std::integral', so 'f' is not checked.
    CHECK(result.cpp1.find("the body of f") == std::string::npos);
}

TEST_CASE("a call takes the arguments of a generic trait from the bound", "[experiments][trait]") {
    const auto result = translate(
        "geo: namespace = {\n"
        "    Into: @trait <T> type = { into: (this) -> T; }\n"
        "    Source: @trait <T> type = { Item: Into<T>; this: Into<int>; item: (this) -> Item; }\n"
        "}\n"
        "f: <W: geo::Into<int>> (w: W) -> int = w.into();\n"
        "g: <T, W: geo::Into<std::vector<T>>> (w: W) -> std::vector<T> = w.into();\n"
        "h: <S: geo::Source<double>> (s: S) = { i: S::Item = s.item(); _ = i.into(); _ = s.into(); }\n"
        "a: (w: _ is geo::Into<int>) -> int = w.into();\n"
        "e: <W: geo::Into<int>> (w: W) -> int = w.into<int>();\n"
        "k: <A: geo::Into<A>> (x: A) -> A = x.into();\n"
        "main: () = { }\n");
    INFO(result.cpp1);
    REQUIRE_FALSE(result.has_errors());
    const auto count = [&](std::string_view text) {
        auto found = 0;
        for (auto at = result.cpp1.find(text); at != std::string::npos; at = result.cpp1.find(text, at + 1)) ++found;
        return found;
    };
    CHECK(count("::geo::Into_functions::into<int>(") == 4);
    CHECK(count("::geo::Into_functions::into<double>(") == 1);
    CHECK(count("::geo::Into_functions::into<std::vector<T>>(") == 1);
    CHECK(count("::geo::Into_functions::into<A>(") == 1);
    for (const auto* expected : {
             "::geo::Source_Item<S, double> i {",
             "&f<::geo::Into_archetype<int>>)",
             "&h<::geo::Source_archetype<double>>)",
             "auto k(A const& x) -> A requires (geo::Into<A, A>)"}) {
        INFO(expected);
        CHECK(result.cpp1.find(expected) != std::string::npos);
    }
}

TEST_CASE("a trait inside a namespace checks types and functions there", "[experiments][trait]") {
    const auto result = translate(
        "geo: namespace = {\n"
        "    Shape: @trait type = { area: (this) -> double; }\n"
        "    Circle: @impl<Shape> @value type = { area: (this) -> double = 1.0; }\n"
        "    twice: <T: Shape> (x: T) -> double = 2 * x.area();\n"
        "}\n");
    INFO(result.cpp1);
    REQUIRE_FALSE(result.has_errors());
    CHECK(result.cpp1.find(
              "static_assert(::geo::Shape_calls<::geo::Circle>::__cpp2_has_0(), ")
          != std::string::npos);
    CHECK(result.cpp1.find("static_cast<void>(&twice<::geo::Shape_archetype>)") !=
          std::string::npos);
    CHECK(result.cpp1.find("struct dyn_Shape {") != std::string::npos);
}

TEST_CASE("T::f() calls a trait function without this", "[experiments][trait]") {
    const auto result = translate(
        "geo: namespace = {\n"
        "    Default: @trait type = { make: () -> Self; }\n"
        "    From: @trait <T> type = { from: (x: T) -> Self; }\n"
        "    Source: @trait type = { Item: Default; }\n"
        "}\n"
        "C: type = { make: () -> int = 1; }\n"
        "A: type == int;\n"
        "a: <T: geo::Default> () -> T = T::make();\n"
        "b: <T, U: geo::From<T>> (x: T) -> U = U::from(x);\n"
        "c: <S: geo::Source> () = { _ = S::Item::make(); }\n"
        "d: <T> () -> T requires geo::Default<T> && std::regular<T> = T::make();\n"
        "e: <T> () = { _ = T::make(); }\n"
        "f: () = { _ = int::make(); }\n"
        "g: () = { using geo::Default; _ = A::make(); _ = C::make(); _ = std::string::make(); }\n");
    INFO(result.cpp1);
    REQUIRE_FALSE(result.has_errors());
    for (const auto* expected : {
             "return ::geo::Default_functions::make<T>()",
             "return ::geo::From_functions::from<U, T>(x)",
             "::geo::Default_functions::make<::geo::Source_Item<S>>()",
             "T::make()", "int::make()", "::geo::Default_functions::make<A>()", "C::make()",
             "std::string::make()"}) {
        INFO(expected);
        CHECK(result.cpp1.find(expected) != std::string::npos);
    }
    CHECK(result.cpp1.find("dyn_Default") == std::string::npos);
    CHECK(result.cpp1.find("dyn_Source") != std::string::npos);
}

TEST_CASE("@trait and @impl diagnose malformed traits and uses", "[experiments][trait]") {
    const auto result = translate(
        "Shape: @trait type = {\n"                       // 1
        "    area: (this) -> double;\n"                  // 2
        "    ok: (this) -> double = 1.0;\n"              // 3
        "    x: int = 0;\n"                              // 4
        "    sink: (move this) -> int;\n"                // 5
        "    ded: (this) -> _;\n"                        // 6
        "}\n"                                            // 7
        "Marker: @trait type = { }\n"                    // 8
        "Tpl: @trait <T: type = int> type = { }\n"       // 9
        "C: @impl type = { }\n"                          // 10
        "D: @impl<Shape, Shape, Shape> type = { }\n"     // 11
        "E: @impl<Shape, C> type = { y: int = 0; }\n"    // 12
        "F: @impl<Shape, C> <T> type = { }\n"            // 13
        "use: (s: Shape) -> Shape = s;\n"                // 14
        "main: () = { v: Shape = (); }\n"               // 15
        "G: @impl<std::regular> type = { }\n"           // 16
        "Outer: type = {\n"                             // 17
        "    Inner: @trait type = { f: (this); }\n"     // 18
        "}\n"                                           // 19
        "H: @impl<C> type = { }\n");                    // 20
    CHECK(has_diagnostic(result, "trait-member-kind", 4));
    CHECK(has_diagnostic(result, "trait-function-this", 5));
    CHECK(has_diagnostic(result, "trait-deduced-return", 6));
    CHECK(has_diagnostic(result, "trait-template-parameter", 9));
    CHECK(has_diagnostic(result, "impl-arguments", 10));
    CHECK(has_diagnostic(result, "impl-arguments", 11));
    CHECK(has_diagnostic(result, "impl-member-kind", 12));
    CHECK(has_diagnostic(result, "impl-template-parameter", 13));
    CHECK(has_diagnostic(result, "trait-as-type", 14));
    CHECK(has_diagnostic(result, "trait-as-type", 15));
    CHECK_FALSE(has_diagnostic(result, "impl-not-trait", 16));
    CHECK(has_diagnostic(result, "impl-not-trait", 20));
    CHECK(has_diagnostic(result, "trait-scope", 18));
    const auto as_type = std::find_if(result.diagnostics.begin(), result.diagnostics.end(),
        [](const auto& issue) { return issue.code == "trait-as-type"; });
    REQUIRE(as_type != result.diagnostics.end());
    CHECK(as_type->message == "'Shape' is a trait, not a type; use 'dyn_Shape' for a value of "
                              "any type satisfying it, or constrain a template parameter with it");
}

TEST_CASE("@impl of a trait this translation unit does not declare checks the concept",
          "[experiments][trait][hunt]") {
    const auto result = translate(
        "V: @impl<std::regular> @value type = { public n: int = 0; }\n"
        "main: () = { }\n");
    INFO(result.cpp1);
    REQUIRE_FALSE(result.has_errors());
    CHECK(result.cpp1.find("static_assert(std::regular<::V>, \"V does not satisfy std::regular\");") !=
          std::string::npos);
}

TEST_CASE("a malformed trait's functions are not reported as missing bodies",
          "[experiments][trait][hunt]") {
    const auto result = translate(
        "Sink: @trait type = {\n"                       // 1
        "    put: (inout this, s: int) -> int;\n"       // 2
        "    get: <T> (this) -> T;\n"                   // 3
        "    peek: (this, n: int = 1) -> int;\n"        // 4
        "}\n"
        "main: () = { }\n");
    CHECK(has_diagnostic(result, "trait-function-form", 3));
    CHECK(has_diagnostic(result, "trait-default-argument", 4));
    CHECK(result.diagnostics.size() == 2);
}

TEST_CASE("a trait within a type is not a type", "[experiments][trait][hunt]") {
    const auto result = translate(
        "Shape: @trait type = { area: (this) -> double; }\n"         // 1
        "C: @value type = { area: (this) -> double = 1; }\n"         // 2
        "x: int = 0;\n"                                              // 3
        "p: *Shape = x&;\n"                                          // 4
        "v: std::vector<Shape> = ();\n"                              // 5
        "A: type ==\n"                                               // 6
        "    std::map<int, *Shape>;\n"                               // 7
        "f: (g: *(s: Shape) -> int) = { }\n"                         // 8
        "k: (s: _ is Shape) = { }\n"                                 // 9
        "B: type == std::bool_constant<Shape<C>>;\n"                 // 10
        "ok: (v: std::vector<dyn_Shape>) = { }\n"                    // 11
        "main: () = { }\n");
    CHECK(has_diagnostic(result, "trait-as-type", 4));
    CHECK(has_diagnostic(result, "trait-as-type", 5));
    CHECK(has_diagnostic(result, "trait-as-type", 7));
    CHECK(has_diagnostic(result, "trait-as-type", 8));
    CHECK(result.diagnostics.size() == 4);
}

TEST_CASE("an @impl<Trait, Type> cannot be in a template, nor a template checked against a concept",
          "[experiments][trait][hunt]") {
    const auto result = translate(
        "Shape: @trait type = { area: (this) -> double; }\n"                        // 1
        "Outer: <T> type = {\n"                                                     // 2
        "    Inner: @impl<Shape> @value type = { area: (this) -> double = 3; }\n"  // 3
        "    Marker: @impl<Shape, Inner> type = { }\n"                              // 4
        "    Regular: @impl<std::regular> @value type = { }\n"                      // 5
        "}\n"
        "main: () = { }\n");
    CHECK(has_diagnostic(result, "impl-template-type", 4));
    CHECK(has_diagnostic(result, "impl-template-type", 5));
    CHECK(result.diagnostics.size() == 2);
}

TEST_CASE("a trait function is an operator that an expression can call",
          "[experiments][trait][hunt]") {
    const auto result = translate(
        "Num: @trait type = {\n"                         // 1
        "    operator+: (this, o: int) -> int;\n"        // 2
        "    operator-: (this) -> int;\n"                // 3
        "    operator-: (this, o: int) -> int;\n"        // 4
        "    operator(): (this, a: int, b: int);\n"      // 5
        "    operator*: (this, a: int, b: int) -> int;\n"  // 6
        "    operator~: (this, a: int) -> int;\n"        // 7
        "    operator->: (this) -> *int;\n"              // 8
        "    operator/: (a: int, b: int) -> int;\n"      // 9
        "    operator=: (out this);\n"                   // 10
        "    operator==: (this, that) -> bool;\n"        // 11
        "}\n"
        "main: () = { }\n");
    for (const auto line : {6, 7, 8, 9}) CHECK(has_diagnostic(result, "trait-function-form", line));
    CHECK(has_diagnostic(result, "trait-generic-parameter", 11));
    CHECK(std::ranges::all_of(result.diagnostics, [](const auto& value) { return value.span.begin.line >= 6; }));
}

TEST_CASE("an implementation from outside a type has no operator that only the type has",
          "[experiments][trait]") {
    const auto result = translate(
        "At: @trait type = { operator[]: (this, i: int) -> char; }\n"                        // 1
        "Add: @trait <R> type = { operator+: (this, r: R) -> Self; }\n"                       // 2
        "A: @impl<At, std::string> type = {\n"                                                // 3
        "    operator[]: (s: std::string, i: int) -> char = s[i];\n"                          // 4
        "}\n"
        "B: @impl<Add<int>, int> type = {\n"                                                  // 6
        "    operator+: (a: int, b: int) -> int = a - b;\n"                                   // 7
        "}\n"
        "C: @impl<Add<std::string>, int> type = {\n"                                          // 9
        "    operator+: (a: int, b: std::string) -> int = a + b.ssize();\n"
        "}\n"
        "main: () = { }\n");
    CHECK(has_diagnostic(result, "impl-operator", 4));
    CHECK(has_diagnostic(result, "impl-operator", 7));
    CHECK(result.diagnostics.size() == 2);
}

TEST_CASE("a program with a trait, dyn values and a generic function compiles and runs",
          "[experiments][trait][runtime]") {
    const auto result = translate(shapes_source);
    INFO(result.cpp1);
    REQUIRE_FALSE(result.has_errors());
    if (std::string{CPPFRONTIER_GXX}.empty()) SKIP("g++ is unavailable");
    const auto run = compile(result.cpp1, "shapes", true);
    INFO(run.output);
    REQUIRE_FALSE(run.timed_out);
    REQUIRE(run.exit_status == 0);
    CHECK(run.output == "circle 12.000000\nsquare 16.000000\ncircle 12\n");
}

TEST_CASE("a type claiming @impl without the trait's functions fails to compile",
          "[experiments][trait][runtime]") {
    const auto result = translate(
        "Shape: @trait type = { area: (this) -> double; }\n"
        "Blob: @impl<Shape> @value type = { size: int = 0; }\n"
        "main: () = { }\n");
    INFO(result.cpp1);
    REQUIRE_FALSE(result.has_errors());
    if (std::string{CPPFRONTIER_GXX}.empty()) SKIP("g++ is unavailable");
    const auto compiled = compile(result.cpp1, "bad-impl", false);
    INFO(compiled.output);
    REQUIRE_FALSE(compiled.timed_out);
    CHECK(compiled.exit_status != 0);
    CHECK(compiled.output.find("'Blob' does not have the function 'area' of the trait 'Shape'") !=
          std::string::npos);
}

TEST_CASE("a generic body using more than its trait fails to compile", "[experiments][trait][runtime]") {
    const auto result = translate(
        "Shape: @trait type = { area: (this) -> double; }\n"
        "twice: <T: Shape> (x: T) -> double = x.area() + x.perimeter();\n"
        "main: () = { }\n");
    INFO(result.cpp1);
    REQUIRE_FALSE(result.has_errors());
    if (std::string{CPPFRONTIER_GXX}.empty()) SKIP("g++ is unavailable");
    const auto compiled = compile(result.cpp1, "bad-body", false);
    INFO(compiled.output);
    REQUIRE_FALSE(compiled.timed_out);
    CHECK(compiled.exit_status != 0);
    CHECK(compiled.output.find("Shape_archetype") != std::string::npos);
    CHECK(compiled.output.find("perimeter") != std::string::npos);
}

TEST_CASE("a trait is resolved by name lookup", "[experiments][trait]") {
    const auto result = translate(
        "a: namespace = { Shape: @trait type = { area: (this) -> double; } }\n"
        "b: namespace = {\n"
        "    Shape: @value type = { area: (this) -> double = 1.0; }\n"
        "    f: (s: Shape) -> double = s.area();\n"
        "    Unit: @impl<a::Shape> @value type = { area: (this) -> double = 1.0; }\n"
        "}\n");
    INFO(result.cpp1);
    CHECK_FALSE(result.has_errors());
    CHECK(result.cpp1.find("static_assert(::a::Shape_calls<::b::Unit>::__cpp2_has_0(), ")
          != std::string::npos);
}

TEST_CASE("@trait and @impl are unsupported unless the experiment is enabled",
          "[experiments][trait]") {
    const auto result = translate(shapes_source, false);
    CHECK(has_diagnostic(result, "unsupported-metaclass", 2));
    CHECK(has_diagnostic(result, "unsupported-metaclass", 7));
    CHECK_FALSE(has_diagnostic(result, "trait-as-type", 1));
    CHECK(result.cpp1.find("concept Shape") == std::string::npos);
}

TEST_CASE("@impl<Trait, Type> diagnoses malformed implementations", "[experiments][trait]") {
    const auto result = translate(
        "Show: @trait type = { show: (this) -> std::string; }\n"  // 1
        "C: @impl<Show, int> type = {\n"                          // 2
        "    show: (this) -> std::string = \"\";\n"               // 3
        "    x: int = 0;\n"                                       // 4
        "    other: () -> int = 0;\n"                             // 5
        "    any: (_) -> int = 0;\n"                              // 6
        "}\n"                                                     // 7
        "D: @impl<Show, int> type = { }\n"                        // 8
        "E: @impl<C, int> type = { }\n"                           // 9
        "F: @impl<Show, long> @value type = { }\n"                // 10
        "G: type = { H: @impl<Show, short> type = { } }\n");      // 11
    CHECK(has_diagnostic(result, "impl-this", 3));
    CHECK(has_diagnostic(result, "impl-member-kind", 4));
    CHECK(has_diagnostic(result, "impl-instance-parameter", 5));
    CHECK(has_diagnostic(result, "impl-instance-parameter", 6));
    CHECK(has_diagnostic(result, "impl-repeated", 8));
    CHECK(has_diagnostic(result, "impl-not-trait", 9));
    CHECK(has_diagnostic(result, "impl-arguments", 10));
    CHECK(has_diagnostic(result, "impl-scope", 11));
    CHECK(result.diagnostics.size() == 8);
}

TEST_CASE("an @impl<Trait, Type> that is a template deduces its parameters from the type", "[experiments][trait]") {
    const auto result = translate(
        "Show: @trait type = { show: (this) -> std::string; }\n"
        "Print: @trait type = { print: (this); }\n"
        "Print_shown: @impl<Print, T> <T: Show> type = { print: (x: T) = std::cout << x.show(); }\n"
        "Show_vector: @impl<Show, std::vector<T>> <T: Show> type = {\n"
        "    show: (v: std::vector<T>) -> std::string = v[0].show();\n"
        "}\n"
        "main: () = { }\n");
    CHECK(result.diagnostics.empty());
    CHECK(result.cpp1.find("cpp2::impl::implementation<\"::Print_shown\">") != std::string::npos);
    CHECK(result.cpp1.find("-> std::type_identity<Print_shown<T>>") != std::string::npos);
    CHECK(result.cpp1.find("std::vector<T> const* const&") != std::string::npos);
    CHECK(result.cpp1.find("::Show_functions::show(x)") != std::string::npos);
    CHECK(result.cpp1.find("&::Show_vector<::Show_archetype>::show") != std::string::npos);
}

TEST_CASE("an @impl<Trait, Type> that is a template diagnoses its form", "[experiments][trait]") {
    const auto result = translate(
        "Show: @trait type = { show: (this) -> std::string; }\n"                             // 1
        "N: namespace = { A: @impl<Show, T> <T> type = { } }\n"                              // 2
        "B: @impl<Show, std::vector<T>> <T, U> type = { }\n"                                 // 3
        "C: @impl<Show, std::vector<T::X>> <T> type = { }\n"                                 // 4
        "D: @impl<std::regular, std::vector<T>> <T> type = { }\n"                            // 5
        "main: () = { }\n");
    CHECK(has_diagnostic(result, "impl-scope", 2));
    CHECK(has_diagnostic(result, "impl-template-parameter", 3));
    CHECK(has_diagnostic(result, "impl-template-parameter", 4));
    CHECK(has_diagnostic(result, "impl-template-type", 5));
    CHECK(result.diagnostics.size() == 4);
}

TEST_CASE("the first parameter of an @impl<Trait, Type> function has the type, through aliases",
          "[experiments][trait][runtime]") {
    const auto result = translate(
        "Show: @trait type = { show: (this) -> std::string; }\n"
        "L: type == long;\n"
        "Show_long: @impl<Show, L> type = { show: (x: long) -> std::string = \"long\"; }\n"
        "Show_int: @impl<Show, int> type = { show: (x: short) -> std::string = \"short\"; }\n"
        "main: () = { }\n");
    INFO(result.cpp1);
    REQUIRE_FALSE(result.has_errors());
    // The compiler compares the types, since the Cpp2 names may be aliases.
    CHECK(result.cpp1.find("static_assert(std::is_same_v<long, L>, \"the first parameter of this "
                           "function must have the type the trait is implemented for, 'L'\");") !=
          std::string::npos);
    if (std::string{CPPFRONTIER_GXX}.empty()) SKIP("g++ is unavailable");
    const auto compiled = compile(result.cpp1, "impl-instance", false);
    INFO(compiled.output);
    REQUIRE_FALSE(compiled.timed_out);
    CHECK(compiled.exit_status != 0);
    CHECK(compiled.output.find("static assertion failed: the first parameter of this function must "
                               "have the type the trait is implemented for, 'int'") != std::string::npos);
    CHECK(compiled.output.find("'L'\"") == std::string::npos);
}

TEST_CASE("a call names the functions of a trait only where the trait is in scope",
          "[experiments][trait]") {
    const auto result = translate(
        "io: namespace = {\n"
        "    Write: @trait type = { put: (this); }\n"
        "    Own: @impl<Write> type = { put: (this) = { } }\n"
        "}\n"
        "bound: <W: io::Write> (w: W) = { w.put(); }\n"
        "outside: (w: std::string) = { w.put(); }\n"
        "member: (w: io::Own) = { using io::Write; w.put(); }\n");
    INFO(result.cpp1);
    REQUIRE_FALSE(result.has_errors());
    const auto body = [&](const std::string& head) {
        const auto begin = result.cpp1.find(head + " -> void  {");
        REQUIRE(begin != std::string::npos);
        return result.cpp1.substr(begin, result.cpp1.find("\n}", begin) - begin);
    };
    const auto trait_call = std::string{"using ::io::Write_functions::put; return CPP2_UFCS(put); }()(w)();"};
    CHECK(body("auto bound(W const& w)").find("::io::Write_functions::put(w);") != std::string::npos);
    CHECK(body("auto outside(cpp2::impl::in<std::string> w)").find(trait_call) == std::string::npos);
    // The type visibly has the member.
    CHECK(body("auto member(cpp2::impl::in<io::Own> w)").find(trait_call) == std::string::npos);
}
