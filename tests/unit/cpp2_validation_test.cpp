#include <catch2/catch_all.hpp>
#include <cppfrontier/translator.hpp>
#include "typed_support.hpp"

#include <algorithm>
#include <string>

namespace {

auto has_diagnostic(const cppfrontier::translation_result& result, std::string_view code) -> bool {
    return std::any_of(result.diagnostics.begin(), result.diagnostics.end(),
        [&](const auto& diagnostic) { return diagnostic.code == code; });
}

auto translates(const std::string& source) -> cppfrontier::translation_result {
    return cppfrontier::translator{}.translate_source(source);
}

// `translates` with the typed checks.
auto checked(const std::string& source) -> cppfrontier::translation_result {
    return test_support::translate_checked(source);
}

}

TEST_CASE("multi-word fundamental types are rejected", "[validation][types]") {
    const auto cases = std::vector<std::string>{
        "f: (value: unsigned char) = { }\n",
        "f: (value: long long) = { }\n",
        "f: (value: signed short int) = { }\n",
        "f: (value: long double) = { }\n",
    };
    for (const auto& source : cases) {
        CAPTURE(source);
        const auto result = translates(source);
        CHECK(has_diagnostic(result, "cpp1-multiword-type"));
        CHECK(result.has_errors());
        CHECK(result.cpp1.empty());
    }
}

TEST_CASE("a multi-word type ending in a joined '*' is rejected as one",
          "[validation][types][hunt]") {
    const auto result = translates("main: () = {\n    unsigned int* p = nullptr;\n}\n");
    REQUIRE_FALSE(result.diagnostics.empty());
    CHECK(result.diagnostics.front().code == "cpp1-multiword-type");
    CHECK(result.diagnostics.front().message ==
          "'unsigned int' is an old-style C/C++ multi-word type - did you mean 'uint'?");
}

TEST_CASE("single-word fundamental types remain valid", "[validation][types]") {
    for (const auto& type : {"char", "short", "int", "long", "double", "signed", "unsigned"}) {
        CAPTURE(type);
        const auto result = translates(std::string{"f: (value: "} + type + ") = { }\n");
        CHECK_FALSE(has_diagnostic(result, "cpp1-multiword-type"));
    }
}

TEST_CASE("prefix address-of is rejected but binary ampersand is not",
          "[validation][expressions][address-of]") {
    const auto prefix = translates("f: () = { value := 1; pointer := &value; }\n");
    INFO(prefix.cpp1);
    CHECK(has_diagnostic(prefix, "cpp1-prefix-address-of"));
    CHECK(prefix.has_errors());

    const auto binary = translates("f: (left: int, right: int) -> int = left & right;\n");
    INFO(binary.cpp1);
    CHECK_FALSE(has_diagnostic(binary, "cpp1-prefix-address-of"));
}

TEST_CASE("postfix address-of remains valid", "[validation][expressions][address-of]") {
    const auto result = translates("f: () = { value := 1; pointer := value&; }\n");
    INFO(result.cpp1);
    CHECK_FALSE(has_diagnostic(result, "cpp1-prefix-address-of"));
}

TEST_CASE("a postfix operator before a binary one is not a prefix operator",
          "[validation][expressions][address-of]") {
    for (const auto* source : {
             "f: (x: int, p: int) = { d := x& & p; }\n",
             "f: (x: u32) = { d := x~ & 0xFFu; }\n",
             "f: (p: *int) = { d := p* * 2; e := p* & 1; }\n",
             "f: () = { p: *int = nullptr; v: std::vector<*int> = (); "
             "m: std::map<int, *const int> = (); }\n"}) {
        CAPTURE(source);
        const auto result = translates(source);
        CHECK_FALSE(has_diagnostic(result, "cpp1-prefix-address-of"));
        CHECK_FALSE(has_diagnostic(result, "cpp1-prefix-dereference"));
    }
}

TEST_CASE("adjacent forms that are one operand are not juxtaposed",
          "[validation][expressions][juxtaposition]") {
    for (const auto* source : {
             "f: () -> std::string = \"a\" \"b\";\n",
             "f: () = { using std::operator\"\"sv; std::cout << \"x\"sv; }\n",
             "f: (x: std::any) -> bool = x.operator bool();\n",
             "f: (x: std::string) = { s := requires (i: int) { x + i; }; }\n",
             "W: @value @ordered <U> type = { public u: U = 2; }\n"}) {
        CAPTURE(source);
        const auto result = translates(source);
        CHECK_FALSE(has_diagnostic(result, "juxtaposed-operands"));
        CHECK_FALSE(has_diagnostic(result, "unexpected-metafunction"));
    }
}

TEST_CASE("a typed receiver is one error", "[validation][parameters]") {
    const auto result = translates("X: type = { operator=: (out this, that: X) = { } }\n");
    REQUIRE(result.diagnostics.size() == 1);
    CHECK(result.diagnostics[0].message ==
          "a 'this' or 'that' parameter knows its type; remove the ':'");
}

TEST_CASE("capture syntax is rejected explicitly rather than miscompiled",
          "[validation][captures]") {
    const auto result = translates("f: (value: int) -> int = value$;\n");
    INFO(result.cpp1);
    CHECK(has_diagnostic(result, "unsupported-capture"));
    CHECK(result.has_errors());
    CHECK(result.cpp1.empty());
}

TEST_CASE("the capture diagnostic names every place a capture may appear",
          "[validation][captures][review]") {
    const auto result = translates("f: (value: int) -> int = value$;\n");
    CHECK(std::any_of(result.diagnostics.begin(), result.diagnostics.end(), [](const auto& value) {
        return value.code == "unsupported-capture" &&
            value.message == "$ captures are supported only in unnamed function expressions, "
                             "postconditions and string interpolations";
    }));
}

TEST_CASE("a capture inside an interpolation outside a function expression says so",
          "[validation][captures][hunt]") {
    // Reported at the `$`, also in a string literal in the interpolation.
    for (const auto& [body, column] : std::vector<std::pair<std::string, std::uint32_t>>{
             {"\"(value$)$\"", 41}, {"\"((value)$)$\"", 43}, {"\"a (1)$ (\\\"[(value$)$]\\\")$\"", 52}}) {
        const auto result = translates("f: (value: int) -> std::string = " + body + ";\n");
        INFO(body);
        CHECK(std::any_of(result.diagnostics.begin(), result.diagnostics.end(), [&](const auto& value) {
            return value.code == "unsupported-capture" && value.span.begin.column == column &&
                value.message == "a $ capture inside a string interpolation is supported only in "
                                 "unnamed function expressions and postconditions - '(expr)$' "
                                 "already reads expr";
        }));
    }
}

TEST_CASE("a capture in an interpolation is checked as one outside a string",
          "[validation][captures][interpolation][hunt]") {
    struct expected final {
        std::string declaration;
        std::string code;
        std::uint32_t column;
    };
    for (const auto& [declaration, code, column] : std::vector<expected>{
             {"f: (x: int) = { g := :() = \"a (x$$)$\"; }", "repeated-capture", 34},
             {"f: (v: std::vector<int>) = { g := :() = \"(v$.size$())$\"; }", "repeated-capture", 50},
             {"f: (v: std::vector<int>) = { g := :() = \"(v$[0]$)$\"; }", "repeated-capture", 48},
             {"f: (x: int) = { g := :() = \"a ((x$)$)$\"; }", "nested-capture", 34},
             {"f: (x: int) = { g := :() = \"(x is x$)$\"; }", "invalid-capture", 36},
             {"f: (x: int) = { g := :() = \"(\\\"(x$$)$\\\")$\"; }", "repeated-capture", 35},
             {"f: (inout x: int) post(x > 0, \"(x$$)$\") = { }", "repeated-capture", 35},
             {"f: (inout x: int) post(x > 0, \"((x$)$)$\") = { }", "nested-capture", 35},
             {"f: (inout x: int) post(x > 0, \"(x is int$)$\") = { }", "invalid-capture", 41}}) {
        const auto result = translates(declaration + "\n");
        INFO(declaration);
        REQUIRE(result.diagnostics.size() == 1);
        CHECK(result.diagnostics.front().code == code);
        CHECK(result.diagnostics.front().span.begin.column == column);
    }
}

TEST_CASE("a postfix expression captures at most once", "[validation][captures]") {
    const auto result = translates(
        "S: type = { show: (this) -> int = 1; }\n"
        "main: () = { x: S = (); f := :() = x$.show$(); _ = f(); }\n");
    REQUIRE(result.diagnostics.size() == 1);
    CHECK(result.diagnostics.front().code == "repeated-capture");
    CHECK(result.diagnostics.front().message ==
          "$ (capture) can appear at most once in a single postfix-expression");
    CHECK(result.diagnostics.front().span.begin.column == 43);
    CHECK_FALSE(translates("main: () = { v: std::vector<int> = (1); "
                           "f := :() = v$.size() + v$.size(); _ = f(); }\n").has_errors());
}

TEST_CASE("a postcondition with a contract group may capture",
          "[validation][captures][ports]") {
    const auto result = translates(
        "s: type = {\n"
        "    items: std::vector<int> = ();\n"
        "    report_violation: (this, m: * const char) = { }\n"
        "    push: (inout this, v: int)\n"
        "        post<this>(items.ssize() == items.ssize()$ + 1)\n"
        "        post<cpp2::testing, true>(items.ssize() > items.ssize()$)\n"
        "    = { items.push_back(v); }\n"
        "}\n");
    INFO(result.cpp1);
    CHECK_FALSE(result.has_errors());
}

TEST_CASE("dollar signs inside string literals are not capture tokens",
          "[validation][captures][literals]") {
    const auto result = translates("f: () = { std::cout << \"$100\"; }\n");
    INFO(result.cpp1);
    CHECK_FALSE(has_diagnostic(result, "unsupported-capture"));
}

TEST_CASE("validation applies only to Cpp2 sections", "[validation][mixed]") {
    const auto result = translates(
        "int main() { int a = 1; int b = 2; return a & b; }\n"
        "#include <iostream>\n");
    for (const auto& diagnostic : result.diagnostics) {
        INFO(diagnostic.code << ": " << diagnostic.message);
    }
    CHECK_FALSE(result.has_errors());
}

TEST_CASE("namespaces are rejected inside types but allowed inside namespaces",
          "[validation][namespaces][types]") {
    const auto inside_type = translates(
        "Widget: type = { nested: namespace = { value: int = 0; } }\n");
    INFO(inside_type.cpp1);
    CHECK(has_diagnostic(inside_type, "namespace-in-type"));
    CHECK(inside_type.has_errors());

    const auto alias = translates("N: namespace = { }\nWidget: type = { M: namespace == N; }\n");
    REQUIRE(has_diagnostic(alias, "namespace-in-type"));
    CHECK(alias.diagnostics.front().message.find("namespace aliases") != std::string::npos);

    const auto inside_namespace = translates(
        "outer: namespace = { nested: namespace = { value: int = 0; } }\n");
    INFO(inside_namespace.cpp1);
    CHECK_FALSE(has_diagnostic(inside_namespace, "namespace-in-type"));
}

TEST_CASE("throw requires parentheses around its operand", "[validation][exceptions]") {
    const auto result = translates(
        "#include <exception>\n"
        "f: () = { throw 42; }\n");
    INFO(result.cpp1);
    CHECK(has_diagnostic(result, "throw-requires-parentheses"));
    CHECK(result.has_errors());
}

TEST_CASE("try requires a reachable catch and well-formed catch bodies",
          "[validation][exceptions]") {
    const auto missing_handler = translates("f: () = { try { throw(42); } }\n");
    CHECK(has_diagnostic(missing_handler, "missing-catch-handler"));

    const auto missing_parameter = translates(
        "f: () = { try { throw(42); } catch { return; } }\n");
    CHECK(has_diagnostic(missing_parameter, "expected-catch-parameters"));

    const auto missing_body = translates(
        "f: () = { try { throw(42); } catch (i: int) }\n");
    CHECK(has_diagnostic(missing_body, "expected-catch-body"));

    const auto untyped_named_catch = translates(
        "f: () = { try { throw(42); } catch (error) { return; } }\n");
    CHECK(has_diagnostic(untyped_named_catch, "catch-parameter-requires-type"));
}

TEST_CASE("a function type written with ':' is diagnosed", "[validation][types][upstream-1310]") {
    CHECK(has_diagnostic(translates(
        "require_fn: type == std::function<:(copy b: bool, copy s: std::string) -> void>;\n"),
        "function-type-colon"));
    const auto plain = translates(
        "require_fn: type == std::function<(copy b: bool) -> void>;\n");
    INFO(plain.cpp1);
    CHECK_FALSE(has_diagnostic(plain, "function-type-colon"));
    CHECK(plain.cpp1.find("using require_fn = std::function<void(bool b)>;") != std::string::npos);
    CHECK_FALSE(has_diagnostic(translates("main: () = { x := f(1, :(y) = y); }\n"),
                               "function-type-colon"));
}

TEST_CASE("a typed value may end its type with '>='", "[validation][types][ports]") {
    const auto result = translates(
        "h: (v: std::vector<int>) = { }\n"
        "main: () = { h(:std::vector<int>=(1)); h((:std::vector<std::vector<int>>=())); }\n");
    INFO(result.cpp1);
    CHECK_FALSE(result.has_errors());
    CHECK(has_diagnostic(translates("main: () = { h(:std::vector<int>); }\n"),
                         "typed-value-initializer"));
}

TEST_CASE("an inspect expression after '*' or '&' is a binary operand",
          "[validation][expressions][inspect][hunt]") {
    const auto result = translates(
        "main: () = {\n    x := 5;\n"
        "    std::cout << (2 * inspect x -> int { is 5 = 3; is _ = 2; });\n"
        "    y := 6 & inspect x -> int { is _ = 2; };\n}\n");
    INFO(result.cpp1);
    CHECK_FALSE(result.has_errors());
    CHECK(result.cpp1.find("(2 * [&]") != std::string::npos);
    CHECK(result.cpp1.find("6 & [&]") != std::string::npos);
}

TEST_CASE("prefix increment is rejected but postfix increment is not",
          "[validation][expressions][review]") {
    CHECK(has_diagnostic(translates("main: () = { i := 0; ++i; }\n"), "cpp1-prefix-increment"));
    CHECK(has_diagnostic(translates("main: () = { i := 0; x := --i; }\n"), "cpp1-prefix-increment"));
    const auto postfix = translates("main: () = { i := 0; i++; j := i--; }\n");
    INFO(postfix.cpp1);
    CHECK_FALSE(postfix.has_errors());
}

TEST_CASE("pointer-to-member operators are rejected", "[validation][expressions][review]") {
    CHECK(has_diagnostic(translates(
        "V: type = { f: (this) -> int = 1; }\n"
        "main: () = { v: V = (); pm := V::f&; x := (v.*pm)(); }\n"),
        "pointer-to-member-operator"));
    const auto pointer_return = translates("f: (inout i: int) -> *int = i&;\n");
    INFO(pointer_return.cpp1);
    CHECK_FALSE(pointer_return.has_errors());
}

TEST_CASE("incomplete statements are rejected", "[validation][statements][review]") {
    CHECK(has_diagnostic(translates("main: () = { r := 0; r = ; }\n"), "incomplete-expression"));
    CHECK(has_diagnostic(translates("main: () = { r := 0; r += ; }\n"), "incomplete-expression"));
    CHECK(has_diagnostic(translates("main: () = { x := :int = 7;.neg(); }\n"),
                         "invalid-statement"));
    CHECK(has_diagnostic(translates("main: () = { (); }\n"), "invalid-statement"));
    CHECK(has_diagnostic(translates("main: () = { if true { } (); }\n"), "invalid-statement"));
    // `();` after an expression body's `;` invokes the function expression.
    CHECK_FALSE(translates("f: () -> int = { return :() -> int = 1; (); }\n").has_errors());
}

TEST_CASE("a contract condition cannot be a declaration", "[validation][contracts][review]") {
    CHECK(has_diagnostic(translates(
        "T: type = { f: (this) -> (r: int) post(r: r >= 0) = { r = 1; } }\n"),
        "contract-declaration"));
    const auto valid = translates(
        "f: (v: std::vector<int>) -> (r: int) pre<bounds_safety>(v.ssize() > 0, \"empty\") "
        "post(r >= 0) pre(std::all_of(v.begin(), v.end(), :(x) = x >= 0)) = { r = v[0]; }\n");
    for (const auto& diagnostic : valid.diagnostics) INFO(diagnostic.message);
    CHECK_FALSE(valid.has_errors());
}

TEST_CASE("a parenthesized for range is grouping unless it lists two or more elements",
          "[validation][syntax][for]") {
    const auto result = translates(
        "f: (v: std::vector<int>) = {\n"
        "    for (v) do (e) { _ = e; }\n"
        "    for (v,) do (e) { _ = e; }\n"
        "    for ((v)) do (e) { _ = e; }\n"
        "    for (((3, 4))) do (e) { _ = e; }\n"
        "    for (0, 1, 2) do (e) { _ = e; }\n"
        "    for (0, 1, 2,) do (e) { _ = e; }\n"
        "    x := (1 + 2,) * 3;\n"
        "    _ = x;\n"
        "}\n");
    INFO(result.cpp1);
    CHECK_FALSE(result.has_errors());
    CHECK(result.cpp1.find(": (v)) {") != std::string::npos);
    CHECK(result.cpp1.find(": { v }") == std::string::npos);
    CHECK(result.cpp1.find(": { v, }") == std::string::npos);
    CHECK(result.cpp1.find(": { 3, 4 }) {") != std::string::npos);
    CHECK(result.cpp1.find(": { 0, 1, 2 }) {") != std::string::npos);
    CHECK(result.cpp1.find(": { 0, 1, 2, }) {") != std::string::npos);
    CHECK(result.cpp1.find("auto x = (1 + 2) * 3;") != std::string::npos);
}

TEST_CASE("throw takes one parenthesized value, or none to rethrow", "[validation][exceptions]") {
    const auto rethrow = translates(
        "f: () = { try { throw(1); } catch (_) { throw; } }\n"
        "g: () = { throw(1,); }\n");
    INFO(rethrow.cpp1);
    CHECK_FALSE(rethrow.has_errors());
    CHECK(rethrow.cpp1.find("throw;") != std::string::npos);
    CHECK(rethrow.cpp1.find("throw(1);") != std::string::npos);

    for (const auto* source : {"f: () = { throw(); }\n", "f: () = { throw ( ); }\n",
                               "f: () = { throw(1, 2); }\n"}) {
        CAPTURE(source);
        const auto result = translates(source);
        CHECK(has_diagnostic(result, "invalid-throw"));
    }
}

TEST_CASE("conversion functions are diagnosed once wherever they are declared",
          "[validation][types]") {
    for (const auto* source : {
             "S: type = { operator int: (this) -> int = 1; }\n",
             "S: type = { public operator std::string: (this) -> std::string = { return \"\"; } }\n",
             "operator bool: () -> bool = true;\n"}) {
        CAPTURE(source);
        const auto result = translates(source);
        REQUIRE(result.diagnostics.size() == 1);
        CHECK(result.diagnostics.front().code == "conversion-function");
        CHECK(result.diagnostics.front().message.find("implicit out this") != std::string::npos);
    }
    // Calling a Cpp1 conversion function is an ordinary member call.
    CHECK_FALSE(translates("f: (x: std::any) -> bool = x.operator bool();\n").has_errors());
}

TEST_CASE("the order of defaulted parameters is left to the Cpp1 compiler",
          "[validation][templates][functions]") {
    for (const auto* source : {
             "f: <T = int, U> (x: U) = { }\n",
             "f: (a: int = 1, b: int) = { }\n",
             "f: <T = int, Ts...> (x...: Ts) = { }\n"}) {
        CAPTURE(source);
        CHECK_FALSE(translates(source).has_errors());
    }
}

TEST_CASE("template arguments use Cpp2 type syntax", "[validation][templates][types]") {
    const auto message = [](const std::string& source) {
        const auto result = translates(source);
        for (const auto& diagnostic : result.diagnostics) {
            if (diagnostic.code == "cpp1-declarator-in-template-argument") return diagnostic.message;
        }
        return std::string{};
    };
    CHECK(message("f: (p: *int) = { _ = unchecked_cast<Derived const&>(p); }\n") ==
          "'Derived const&' is a Cpp1 declarator; write the Cpp2 type 'const Derived'; "
          "Cpp2 types have no references");
    CHECK(message("v: std::vector<const char*> = ();\n") ==
          "'const char*' is a Cpp1 declarator; write the Cpp2 type '*const char'");
    CHECK(message("v: std::vector<int*> = ();\n") ==
          "'int*' is a Cpp1 declarator; write the Cpp2 type '*int'");
    CHECK(message("b: bool = std::is_same_v<char* const, int>;\n") ==
          "'char* const' is a Cpp1 declarator; write the Cpp2 type 'const *char'");
    CHECK(message("b: bool = std::is_same_v<std::string&&, int>;\n") ==
          "'std::string&&' is a Cpp1 declarator; write the Cpp2 type 'std::string'; "
          "Cpp2 types have no references");
    CHECK(message("v: std::vector<std::vector<int const>> = ();\n") ==
          "'int const' is a Cpp1 declarator; write the Cpp2 type 'const int'");

    // Cpp2 qualifiers, and postfix `*` and `&` expressions, are not declarators.
    for (const auto* source : {
             "v: std::vector<*const char> = ();\n",
             "v: std::vector<const * * const int> = ();\n",
             "v: std::vector<const int> = ();\n",
             "N: int == 2; a: std::array<int, N> = ();\n",
             "f: (p: *int) = { a: std::array<int, 1> = (); _ = a; _ = std::is_same_v<p*, int>; }\n",
             "f: (a: int, b: int) -> bool = a < b && b > a;\n"}) {
        CAPTURE(source);
        CHECK(message(source).empty());
    }
}

TEST_CASE("a template argument ending in a postfix star is rejected",
          "[validation][templates]") {
    const auto rejected = translates(
        "Foo: type = { }\n"
        "a: std::vector<Foo*> = ();\n"
        "b: std::map<int, std::string**> = ();\n");
    auto messages = std::vector<std::string>{};
    for (const auto& value : rejected.diagnostics) {
        if (value.code == "postfix-star-in-template-argument") messages.push_back(value.message);
    }
    CHECK(messages == std::vector<std::string>{
        "'Foo*' is a dereference in Cpp2; write '*Foo' for a pointer type, or '(Foo*)' for a "
        "dereference",
        "'std::string**' is a dereference in Cpp2; write '**std::string' for a pointer type, or "
        "'(std::string**)' for a dereference"});

    const auto accepted = translates(
        "Foo: type = { }\n"
        "n: int == 2;\n"
        "p: *const int == n&;\n"
        "a: std::vector<*Foo> = ();\n"
        "b: std::array<int, (p*)> = ();\n"
        "c: std::array<int, n * 2> = ();\n");
    CHECK_FALSE(accepted.has_errors());
}

TEST_CASE("requires-expression parameters use Cpp2 syntax", "[validation][requires]") {
    const auto result = translates(
        "a: <T> concept = requires (x: T, inout y: T, copy z: std::map<int, T>) { y += x; };\n"
        "b: <T> concept = std::integral<T> && requires (move x: T, f: (n: int) -> T) { f(x); };\n"
        "c: <T> (x: T) -> T requires requires (v: T) { v + v; } = x + x;\n"
        "d: <T> (x: T) -> T requires std::integral<T> && requires { x - x; } = x;\n");
    INFO(result.cpp1);
    REQUIRE_FALSE(result.has_errors());
    const auto has = [&](std::string_view text) {
        return result.cpp1.find(text) != std::string::npos;
    };
    CHECK(has("requires (T const& x, T& y, std::map<int, T> z) { y += x; }"));
    CHECK(has("std::integral<T> && requires (T&& x, T f(cpp2::impl::in<int> n)) { f(x); }"));
    CHECK(has("requires (requires (T const& v) { v + v; })"));
    CHECK(has("requires (std::integral<T> && requires { x - x; })"));

    CHECK(has_diagnostic(translates("c: <T> concept = requires (T x) { x + x; };\n"),
                         "cpp1-requires-parameter"));
}

TEST_CASE("a requires-expression parameter's type is a Cpp2 type", "[validation][requires][hunt]") {
    const auto code = [](std::string_view parameter) {
        const auto result = translates("c: <T> concept = requires (a: T, " +
                                       std::string{parameter} + ") { a; };\n");
        return result.diagnostics.size() == 1 ? result.diagnostics.front().code : std::string{};
    };
    CHECK(code("b: int&") == "cpp1-reference-type");
    CHECK(code("b: int*") == "cpp1-declarator");
    CHECK(code("b: int[3]") == "unexpected-type-token");
    CHECK(code("b: typename T::x") == "cpp1-typename");
    CHECK(code("b: const int") == "const-parameter");
    CHECK(code("inout b: const T") == "const-parameter");
    CHECK_FALSE(translates("c: <T> concept = requires (a: T, copy b: const int, p: *const T, "
                           "q: std::vector<*T>, r: type T::x) { a; };\n").has_errors());
}

TEST_CASE("a requirement with 'as' is rejected", "[validation][requires][hunt]") {
    const auto result = translates(
        "a: <T> concept = requires (t: T) { t as int; };\n"
        "b: <T> concept = requires { (T() as int) + 1; };\n");
    REQUIRE(result.diagnostics.size() == 2);
    CHECK(result.diagnostics.front().code == "requires-as");
    CHECK(result.diagnostics.front().span.begin.column == 38);
    CHECK(result.diagnostics.front().message ==
          "a requirement does not test whether 'as' converts; write "
          "'std::convertible_to<T, U>', or 'x is T' for a type test");
    CHECK(result.diagnostics.back().code == "requires-as");
    // A parameter pack named `as` is a name.
    CHECK_FALSE(translates("c: <Ts...> concept = requires (as...: Ts) { (as + ...); };\n")
                    .has_errors());
}

TEST_CASE("a token outside every parsed expression is rejected",
          "[validation][expressions][review]") {
    for (const auto& source : {
             "f: (a: int) = { x := a + ; }\n",
             "f: () = { x := / 3; }\n",
             "g: (x: int) = { } f: () = { g(,); }\n",
             "f: () = { x := (1,,2); }\n",
             "f: (a: std::string) = { x := a.; }\n",
             "f: (a: int) = { x := a is; }\n",
             "f: (a: int) = { x := a as int as; }\n",
             "f: (a: int) = { g(is int); }\n",
             "f: () -> int = { return 1 +; }\n",
             "f: (a: int) pre(a > ) = { }\n",
             "f: (a: int) = { if a < { } }\n",
             "f: (a: int = 1 +) = { }\n",
             "f: <N: int = 1 +> () = { }\n",
         }) {
        CAPTURE(source);
        const auto result = translates(source);
        CHECK(has_diagnostic(result, "incomplete-expression"));
        CHECK(result.cpp1.empty());
    }
    const auto located = translates("f: () = { x := / 3; }\n");
    REQUIRE(located.diagnostics.size() == 1);
    CHECK(located.diagnostics.front().span.begin.column == 16);
    CHECK(located.diagnostics.front().message ==
          "'/' is not part of an expression - is an operand missing?");
    CHECK(has_diagnostic(translates("f: (a: int = 1 2) pre(a a) = { }\n"),
                         "juxtaposed-operands"));

    const auto valid = translates(
        "S: type = { size: int == 5; }\n"
        "f: (a: S) = { static_assert(decltype(a)::size == 5); x := decltype(a)::size; }\n"
        "g: () = { throw(1); }\n"
        "h: () = { type: int = 3; type = 4; }\n");
    INFO(valid.cpp1);
    CHECK_FALSE(valid.has_errors());
    CHECK(valid.cpp1.find("static_assert(decltype(a)::size == 5);") != std::string::npos);
}

TEST_CASE("a statement keyword is never an operand", "[validation][expressions][review]") {
    for (const auto& source : {
             "f: (a: bool) -> int = { return if a { 1; } }\n",
             "g: (x: int) = { } f: (a: bool) = { g(while a { }); }\n",
             "f: (a: bool) = { x: int = (if a { }); }\n",
             "f: (a: bool) = { x := 1 + if a { }; }\n",
             "f: () = { y := :(x) = if x > 0 { }; }\n",
         }) {
        CAPTURE(source);
        CHECK(has_diagnostic(translates(source), "statement-as-initializer"));
    }
}

TEST_CASE("a throw where an operand goes is reported at the throw", "[validation][expressions][hunt]") {
    const auto result = translates(
        "f: (a: int, b: int) = { }\n"
        "g: (x: int) = {\n"
        "    f(1, throw(2));\n"
        "    y := inspect x -> int { is 1 = 2; is _ = throw(4); };\n"
        "    throw(5);\n"
        "}\n");
    const auto at = [&](std::uint32_t line, std::uint32_t column) {
        return std::any_of(result.diagnostics.begin(), result.diagnostics.end(),
            [&](const auto& diagnostic) {
                return diagnostic.code == "statement-as-initializer" &&
                    diagnostic.span.begin.line == line && diagnostic.span.begin.column == column;
            });
    };
    CHECK(at(3, 10));
    CHECK(at(4, 46));
    CHECK(result.diagnostics.size() == 2);
}

TEST_CASE("a try where a body or an operand goes is reported at the try",
          "[validation][expressions][hunt]") {
    const auto result = translates(
        "f: () = try { } catch (_) { }\n"
        "g: () -> int = try { throw(1); } catch (_) { return 0; }\n"
        "h: () = {\n"
        "    x := 1 + try { 2 };\n"
        "    l := :() = { try { throw(3); } catch (_) { } };\n"
        "}\n");
    const auto at = [&](std::uint32_t line, std::uint32_t column) {
        return std::any_of(result.diagnostics.begin(), result.diagnostics.end(),
            [&](const auto& diagnostic) {
                return diagnostic.code == "statement-as-initializer" &&
                    diagnostic.span.begin.line == line && diagnostic.span.begin.column == column;
            });
    };
    CHECK(at(1, 9));
    CHECK(at(2, 16));
    CHECK(at(4, 14));
    CHECK(result.diagnostics.size() == 3);
}

TEST_CASE("an initializer that begins with assert is reported at the assert",
          "[validation][contracts][hunt]") {
    const auto result = translates(
        "x: bool = assert(true);\n"
        "f: (x: int) = assert<cpp2::testing>(x > 0);\n"
        "g: () == assert(true);\n"
        "t: type = { m: bool = assert(true); }\n"
        "h: () = {\n"
        "    y := assert(true);\n"
        "    z: bool = assert(true);\n"
        "    l := :(v: int) = assert(v > 0);\n"
        "}\n");
    const auto at = [&](std::uint32_t line, std::uint32_t column) {
        return std::any_of(result.diagnostics.begin(), result.diagnostics.end(),
            [&](const auto& diagnostic) {
                return diagnostic.code == "statement-as-initializer" &&
                    diagnostic.span.begin.line == line && diagnostic.span.begin.column == column;
            });
    };
    CHECK(at(1, 11));
    CHECK(at(2, 15));
    CHECK(at(3, 10));
    CHECK(at(4, 23));
    CHECK(at(6, 10));
    CHECK(at(7, 15));
    CHECK(at(8, 22));
    CHECK(result.diagnostics.size() == 7);
    // An alias's value is an expression, as is a parenthesized initializer.
    const auto valid = translates(
        "assert: (b: bool) -> bool = b;\n"
        "a: bool == assert(true);\n"
        "f: () = { b :== assert(true); c: bool = (assert(true)); }\n");
    INFO(valid.cpp1);
    CHECK_FALSE(valid.has_errors());
}

TEST_CASE("a contract after the requires constraint is rejected",
          "[validation][contracts][review]") {
    const auto result = translates(
        "f: <T> (x: T) -> int requires std::is_integral_v<T> pre(x > 0) = x;\n");
    CHECK(has_diagnostic(result, "contract-after-requires"));
    CHECK(result.cpp1.empty());
    const auto valid = translates(
        "f: <T> (x: T) -> int pre(x > 0) requires std::is_integral_v<T> = x;\n");
    INFO(valid.cpp1);
    CHECK_FALSE(valid.has_errors());
}

TEST_CASE("a function's signature parts are in order", "[validation][contracts][hunt]") {
    for (const auto& source : {
             "f: (x: int) pre(x > 0) -> int = x;\n",
             "f: (x: int) -> int pre(x > 0) -> long = x;\n",
             "f: (x: int) pre(x > 0) throws = { }\n",
             "f: (x: int) throws throws = { }\n",
             "t: type = { f: (this, x: int) pre(x > 0) -> int = x; }\n",
         }) {
        CAPTURE(source);
        CHECK(has_diagnostic(translates(source), "signature-order"));
    }
    const auto valid = translates(
        "f: (x: int) throws -> int pre(x > 0) post(x > 0) pre(x < 9) = x;\n");
    INFO(valid.cpp1);
    CHECK_FALSE(valid.has_errors());
}

TEST_CASE("a template argument of an expression that is a value is checked as one",
          "[validation][templates][juxtaposition][hunt]") {
    for (const auto* source : {
             "f: () -> bool = std::is_same_v<int, a b>;\n",
             "foo: type = { }\nf: () -> bool = std::is_same_v<int, struct foo>;\n",
             "f: () -> bool = std::is_same_v<int, volatile int>;\n",
             "g: <X> () -> bool = true;\nf: <T> (a: int) -> bool = g<std::array<int, a a>>();\n",
         }) {
        CAPTURE(source);
        const auto result = translates(source);
        CHECK(has_diagnostic(result, "juxtaposed-operands"));
        CHECK(result.cpp1.empty());
    }
    for (const auto* source : {
             "f: <T> () -> bool = std::is_same_v<int, typename T::x>;\n",
             "f: <T> () = { x: typename T::x = (); }\n",
             "f: <T> () = { x: std::vector<typename T::x> = (); }\n",
         }) {
        CAPTURE(source);
        CHECK(has_diagnostic(translates(source), "cpp1-typename"));
    }
    const auto valid = translates(
        "f: <T> (a: int) -> bool = std::is_same_v<const int, * const T> && "
        "std::is_same_v<type T::x, int> && std::is_same_v<std::function<(x: int) -> int>, "
        "std::uint8_t> && std::is_same_v<decltype(a), int> && sizeof(std::array<int, sizeof(a)>) > 0u;\n"
        "c: <T> concept = requires { typename T::x; requires std::same_as<type T::x, int>; };\n");
    INFO(valid.cpp1);
    CHECK_FALSE(valid.has_errors());
}

TEST_CASE("a contract written as a function body is juxtaposed with the value",
          "[validation][contracts][hunt]") {
    for (const auto& source : {
             "f: (x: int) -> int == pre(x >= 0) x * x;\n",
             "f: (x: int) -> int = { return post(x) x; }\n",
         }) {
        CAPTURE(source);
        CHECK(has_diagnostic(translates(source), "juxtaposed-operands"));
    }
    const auto valid = translates("pre: (x: int) -> int = x;\nf: (x: int) -> int = pre(x) + 1;\n");
    INFO(valid.cpp1);
    CHECK_FALSE(valid.has_errors());
}

TEST_CASE("string interpolations are checked as expressions",
          "[validation][expressions][review]") {
    CHECK(has_diagnostic(translates("f: (a: int) = { s := \"(a a)$\"; }\n"),
                         "juxtaposed-operands"));
    CHECK(has_diagnostic(translates("f: () = { s := \"(std::max({1, 2}))$\"; }\n"),
                         "braced-list"));
    const auto incomplete = translates("f: () = { s := \"x (1 +)$\"; }\n");
    REQUIRE(incomplete.diagnostics.size() == 1);
    CHECK(incomplete.diagnostics.front().code == "incomplete-expression");
    // At the `+`.
    CHECK(incomplete.diagnostics.front().span.begin.column == 22);
    const auto valid = translates("f: (a: int) = { s := \"(a)$ and (a + 1)$ (a:5)$\"; }\n");
    INFO(valid.cpp1);
    CHECK_FALSE(valid.has_errors());
}

TEST_CASE("an assignment is never used as a value", "[validation][expressions][review]") {
    for (const auto& source : {
             "f: (a: int) = { x: int = a = 3; }\n",
             "f: (inout a: int) = { x := a = 3; }\n",
             "f: (inout a: int, inout b: int) = { a = (b = 3); }\n",
             "g: (x: int) = { } f: (inout a: int) = { g(a = 3); }\n",
             "f: (inout a: int, inout b: int) = { a = b = 3; }\n",
             "f: (inout a: int) = { _ = a = 3; }\n",
             "f: (inout a: int) -> int = { return a = 3; }\n",
             "g: int = 1; x: int = g = 3;\n",
         }) {
        CAPTURE(source);
        CHECK(has_diagnostic(translates(source), "chained-assignment"));
    }
    const auto located = translates("f: (inout a: int) = { x := a = 3; }\n");
    REQUIRE(located.diagnostics.size() == 1);
    CHECK(located.diagnostics.front().span.begin.column == 30);
    const auto valid = translates(
        "f: (inout a: int) = { a = 3; (a += 2); while a < 9 next (a = a + 1) { } }\n"
        "g: (inout a: int) = a = 3;\n"
        "C: <T> concept = requires (inout a: T, b: T) { a = b; };\n");
    INFO(valid.cpp1);
    CHECK_FALSE(valid.has_errors());
    for (const auto& condition : {"if a = 3 { }", "if (a = 3) { }", "while ((a = 3)) { }"}) {
        CAPTURE(condition);
        CHECK(has_diagnostic(translates("f: (inout a: int) = { " + std::string{condition} + " }\n"),
                             "assignment-condition"));
    }
}

TEST_CASE("text the lexer cannot tokenize is reported once", "[validation][expressions][review]") {
    const auto result = translates("f: () = {\n    x := 1 ` 2;\n    z := 1 @ 2;\n}\n");
    // After a lexical error only the lexical errors are reported.
    REQUIRE(result.diagnostics.size() == 1);
    CHECK(result.diagnostics.front().code == "lexer");
    CHECK(has_diagnostic(translates("f: () = {\n    z := 1 @ 2;\n}\n"),
                         "unexpected-metafunction"));
}

TEST_CASE("a malformed member is skipped without leaving the type",
          "[validation][recovery][review]") {
    const auto result = translates(
        "D: type = {\n"
        "    g: (bad bad this) -> int = 3;\n"
        "    operator=: (out this, x: int) = { _ = x; }\n"
        "    k: (1) = { x := 1; }\n"
        "    h: (this) = { }\n"
        "}\n"
        "main: () = { }\n");
    REQUIRE(result.diagnostics.size() == 2);
    CHECK(result.diagnostics[0].span.begin.line == 2);
    CHECK(result.diagnostics[1].span.begin.line == 4);
}

TEST_CASE("an unclosed bracket is reported once, at the bracket",
          "[validation][recovery][review]") {
    const auto result = translates("f: () = {\n    x := g(1, 2;\n    y := 3;\n}\n");
    REQUIRE(result.diagnostics.size() == 1);
    CHECK(result.diagnostics.front().code == "unmatched-open-parenthesis");
    CHECK(result.diagnostics.front().span.begin.line == 2);
    CHECK(result.diagnostics.front().span.begin.column == 11);
    const auto bracket = translates("f: () = { x := a[1; y := 3; }\n");
    REQUIRE(bracket.diagnostics.size() == 1);
    CHECK(bracket.diagnostics.front().code == "unmatched-open-bracket");
}

TEST_CASE("nesting that is too deep is the only diagnostic", "[validation][limits][review]") {
    auto source = std::string{"main: () = { x: "};
    for (auto index = 0; index < 3000; ++index) source += "std::vector<";
    source += "int";
    for (auto index = 0; index < 3000; ++index) source += ">";
    const auto result = translates(source + " = (); }\n");
    REQUIRE(result.diagnostics.size() == 1);
    CHECK(result.diagnostics.front().code == "nesting-too-deep");
}

TEST_CASE("a chain of operators counts toward the nesting limit", "[validation][limits][hunt]") {
    const auto repeat = [](std::string_view text, int count) {
        auto result = std::string{};
        for (auto index = 0; index < count; ++index) result += text;
        return result;
    };
    const auto else_ifs = [&](int count) {
        auto text = std::string{"f: (x: int) -> int = {\n    if x == 0 { return 0; }\n"};
        for (auto index = 1; index < count; ++index) {
            text += "    else if x == " + std::to_string(index) + " { return 1; }\n";
        }
        return text + "    return 2;\n}\n";
    };
    const auto too_deep = [](const std::string& source, std::uint32_t line, std::uint32_t column) {
        const auto result = translates(source);
        REQUIRE(result.diagnostics.size() == 1);
        CHECK(result.diagnostics.front().code == "nesting-too-deep");
        CHECK(result.diagnostics.front().span.begin.line == line);
        CHECK(result.diagnostics.front().span.begin.column == column);
    };
    // Each `else` of an else-if chain is a link for the whole chain.
    CHECK_FALSE(translates(else_ifs(1000)).has_errors());
    too_deep(else_ifs(1030), 2, 5);
    CHECK(translates(else_ifs(1030)).diagnostics.front().message.find("else-if chains") !=
          std::string::npos);
    too_deep(else_ifs(50000), 2, 5);
    // Each postfix operator is a link for its operand: a UFCS call is two.
    const auto ufcs = [&](int count) {
        return "g: (x: int) -> int = x + 1;\nmain: () = { x := 1; y := x" +
            repeat(".g()", count) + "; _ = y; }\n";
    };
    CHECK_FALSE(translates(ufcs(500)).has_errors());
    too_deep(ufcs(520), 2, 27);
    too_deep(ufcs(50000), 2, 27);
    too_deep("f: (p: " + repeat("*", 1100) + "int) = { }\n", 1, 5);
    too_deep("f: (v: std::vector<int>) = { _ = v" + repeat("[0]", 1100) + "; }\n", 1, 34);
    too_deep("f: (p: *int) = { _ = p" + repeat("*", 1100) + "; }\n", 1, 22);
    too_deep("f: (x: int) = { _ = x" + repeat(" as int", 1100) + "; }\n", 1, 21);
    // A range nests its whole statement a level.
    too_deep("f: (x: int) = { _ = x" + repeat(" ..< x", 300) + "; }\n", 1, 17);
    // Function expressions are counted where they are written.
    too_deep("f: () = { g := " + repeat(":() = ", 600) + "{ }; }\n", 1, 11);
    too_deep("f: () = { g := " + repeat(":() = { h := ", 160) + "0;" + repeat(" };", 160) +
             " }\n", 1, 16 + 13 * 145 + 2);
    // So is the expression of an interpolation.
    too_deep("f: (x: int) = { s := \"(" + repeat("(", 300) + "x" + repeat(")", 300) +
             ")$\"; }\n", 1, 24 + 254);
    // Binary and prefix operators nest nothing.
    CHECK_FALSE(translates("f: (x: int) -> int = x" + repeat(" + x.g()", 2000) + ";\n"
                           "g: (x: int) -> int = x;\n").has_errors());
    CHECK_FALSE(translates("f: (x: bool) -> bool = " + repeat("!", 2000) + "x;\n").has_errors());
    // Brackets and chains add up.
    too_deep("f: (x: int) -> int = " + repeat("(", 200) + "x" + repeat(".abs()", 120) +
             repeat(")", 200) + ";\n", 1, 222);
    // A block after a block nests nothing.
    CHECK_FALSE(translates("f: () = { x := 0; " + repeat("{ x = 3; } ", 2000) + "_ = x; }\n")
                    .has_errors());
    CHECK_FALSE(translates("f: (c: bool) = { x := 0; if c { x = 1; } " +
                           repeat("{ x = 3; } ", 2000) + "_ = x; }\n").has_errors());
}

TEST_CASE("an enum of many enumerators is within the nesting limit", "[validation][limits][hunt]") {
    auto source = std::string{"e: @enum type = {\n"};
    for (auto index = 0; index < 300; ++index) source += "    v" + std::to_string(index) + ";\n";
    CHECK_FALSE(translates(source + "}\nmain: () = { _ = e::from_string(\"v1\"); }\n")
                    .has_errors());
}

TEST_CASE("declarations defined ahead of those that name them have no nesting limit",
          "[validation][limits][hunt]") {
    const auto chain = [](int count, const auto& link, const std::string& last) {
        auto text = std::string{};
        for (auto index = 0; index < count; ++index) text += link(index);
        return text + last + "main: () = { }\n";
    };
    const auto aliases = [&](int count) {
        return chain(count, [](int index) {
            return "t" + std::to_string(index) + ": type == t" + std::to_string(index + 1) + ";\n";
        }, "t" + std::to_string(count) + ": type == int;\n");
    };
    CHECK_FALSE(translates(aliases(300)).has_errors());
    CHECK_FALSE(translates(aliases(3000)).has_errors());
    CHECK_FALSE(translates(chain(300, [](int index) {
        return "t" + std::to_string(index) + ": type = { m: t" + std::to_string(index + 1) +
            " = (); }\n";
    }, "t300: type = { }\n")).has_errors());
    // Members of a type, and constants a concept names, in source order or not.
    CHECK_FALSE(translates("o: type = {\n" + chain(300, [](int index) {
        return "  k" + std::to_string(index) + ": int == k" + std::to_string(index + 1) + " + 1;\n";
    }, "  k300: int == 0;\n}\n")).has_errors());
    CHECK_FALSE(translates("k0: int == 0;\n" + chain(300, [](int index) {
        return "k" + std::to_string(index + 1) + ": int == k" + std::to_string(index) + ";\n";
    }, "c: <T> concept = sizeof(T) > k300;\n")).has_errors());
}

TEST_CASE("a requires expression is part of a condition", "[validation][conditions][review]") {
    const auto result = translates(
        "f: (x: _) -> int = {\n"
        "    if constexpr requires { x.size(); } { return 1; }\n"
        "    else if (requires (y: int) { x.at(y); }) { return 2; }\n"
        "    return 0;\n"
        "}\n");
    INFO(result.cpp1);
    CHECK(result.diagnostics.empty());
    CHECK(result.cpp1.find("if constexpr (requires { CPP2_UFCS_NONLOCAL(size)(x)(); }) {") !=
          std::string::npos);
    CHECK(result.cpp1.find("else if ((requires (int const& y) { CPP2_UFCS_NONLOCAL(at)(x)(y); })) {") !=
          std::string::npos);
}

TEST_CASE("a function body follows '='", "[validation][functions][review]") {
    for (const auto* source : {"main: () = { _ = :(x) x + 1; }\n", "f: (x: int) x + 1;\n",
                               "t: type = { f: (x: int) x + 1; }\n"}) {
        CAPTURE(source);
        const auto result = translates(source);
        REQUIRE(result.diagnostics.size() == 1);
        CHECK(result.diagnostics.front().code == "missing-equal-before-body");
    }
    const auto braced = translates("main: () = { _ = :(x) { }; }\n");
    REQUIRE(braced.diagnostics.size() == 1);
    CHECK(braced.diagnostics.front().code == "missing-equal-before-body");
}

TEST_CASE("a local function is rejected by name", "[validation][functions][review]") {
    const auto result = translates("g: () = {\n    f: (x: int) -> int = x + 1;\n}\n");
    REQUIRE(result.diagnostics.size() == 1);
    CHECK(result.diagnostics.front().code == "local-function");
    CHECK(result.diagnostics.front().message.find("'f := :(x) = x + 1;'") != std::string::npos);
}

TEST_CASE("a local operator function is told to move to a namespace or type",
          "[validation][functions][hunt]") {
    const auto result = translates("g: () = {\n    operator+: (x: int) -> int = x + 1;\n}\n");
    REQUIRE(result.diagnostics.size() == 1);
    CHECK(result.diagnostics.front().code == "local-function");
    CHECK(result.diagnostics.front().message ==
          "an operator function cannot be declared in a function body - declare 'operator+' in "
          "a namespace or a type");
}

TEST_CASE("a local function, type or namespace with a body has one diagnostic",
          "[validation][hunt]") {
    for (const auto& [body, code] : std::initializer_list<std::pair<const char*, const char*>>{
             {"f: () = { x := 1; }", "local-function"},
             {"f: (x: int) -> int = { return x; }", "local-function"},
             {"s: type = { x: int = 1; }", "local-type"},
             {"s: type = { }", "local-type"},
             {"s: @struct type = { y: int; }", "local-type"},
             {"s: <T> type = { y: int; }", "local-template"},
             {"n: namespace = { x: int = 1; }", "local-namespace"}}) {
        CAPTURE(body);
        const auto result = translates("main: () = {\n    " + std::string{body} +
                                       "\n    k := 1;\n    std::cout << k;\n}\n");
        REQUIRE(result.diagnostics.size() == 1);
        CHECK(result.diagnostics.front().code == code);
    }
}

TEST_CASE("the statement after a local function, type or namespace body is parsed on its own",
          "[validation][hunt]") {
    for (const auto* body : {"f: () = { x := 1; }", "s: type = { }", "s: type = { x: int = 1; };",
                             "n: namespace = { }"}) {
        CAPTURE(body);
        const auto result = translates("main: () = {\n    " + std::string{body} +
                                       "\n    k: int = ;\n}\n");
        REQUIRE(result.diagnostics.size() == 2);
        CHECK(result.diagnostics.back().code == "missing-initializer");
    }
}

TEST_CASE("an extra semicolon between declarations is rejected", "[validation][review]") {
    for (const auto* source : {"f := :(x: int) -> int = x + 1;;\n",
                               "t: type = { x: int = 1;; }\n"}) {
        CAPTURE(source);
        const auto result = translates(source);
        REQUIRE_FALSE(result.diagnostics.empty());
        CHECK(result.diagnostics.back().code == "empty-declaration");
    }
}

TEST_CASE("a thrown list is rejected", "[validation][throw][review]") {
    const auto result = translates("f: () = { throw((1, 2)); }\n");
    REQUIRE(result.diagnostics.size() == 1);
    CHECK(result.diagnostics.front().code == "invalid-throw");
    CHECK_FALSE(translates("f: () = { throw((1)); throw(g(1, 2)); }\n").has_errors());
}

TEST_CASE("operators Cpp2 cannot declare are named", "[validation][operators][review]") {
    for (const auto* source : {
             "t: type = { operator new: (size: std::size_t) -> *void = nullptr; }\n",
             "operator new[]: (size: std::size_t) -> *void = nullptr;\n",
             "operator delete: (p: *void) = { }\n",
             "t: type = { operator co_await: (this) -> int = 1; }\n",
             "operator \"\" _x: (v: u64) -> u64 = v;\n",
             "operator\"\"_x: (v: u64) -> u64 = v;\n"}) {
        CAPTURE(source);
        const auto result = translates(source);
        REQUIRE(result.diagnostics.size() == 1);
        CHECK(result.diagnostics.front().code == "unsupported-operator");
    }
}

TEST_CASE("a literal operator is named with its suffix", "[validation][operators][hunt]") {
    for (const auto* source : {"operator \"\" _km: (v: u64) -> u64 = v;\n",
                               "operator \"\"_km: (v: u64) -> u64 = v;\n",
                               "t: type = { operator\"\"_km: (v: u64) -> u64 = v; }\n"}) {
        CAPTURE(source);
        const auto result = translates(source);
        REQUIRE(result.diagnostics.size() == 1);
        CHECK(result.diagnostics.front().message.find("'operator\"\" _km'") != std::string::npos);
    }
}

TEST_CASE("a type parameter's default uses Cpp2 type syntax", "[validation][templates][review]") {
    for (const auto* source : {"f: <T: type = int*> () = { }\n", "f: <T = int const> () = { }\n",
                               "f: <U, T = int&> () = { }\n"}) {
        CAPTURE(source);
        const auto result = translates(source);
        REQUIRE(result.diagnostics.size() == 1);
        CHECK(result.diagnostics.front().code == "cpp1-declarator-in-template-argument");
    }
    const auto cpp2 = translates("f: <T: type = *int> () = { }\ng: <U, T = *const int> () = { }\n");
    CHECK(cpp2.diagnostics.empty());
    CHECK(cpp2.cpp1.find("template<typename U, typename T = int const*> auto g() -> void;") !=
          std::string::npos);
}

TEST_CASE("a nested template argument closed by '>>' is checked once, as itself",
          "[validation][templates][hunt]") {
    for (const auto* source : {"v: std::vector<std::vector<int*>> = ();\n",
                               "v: std::vector<std::pair<int, char*>> = ();\n",
                               "v: std::vector<std::vector<std::vector<int*>>> = ();\n"}) {
        CAPTURE(source);
        const auto result = translates(source);
        REQUIRE(result.diagnostics.size() == 1);
        CHECK(result.diagnostics.front().code == "cpp1-declarator-in-template-argument");
        CHECK(result.diagnostics.front().message.starts_with("'" +
            std::string{result.diagnostics.front().message.find("char") != std::string::npos
                ? "char*" : "int*"} + "'"));
    }
}

TEST_CASE("only a trailing comma may end an empty template argument",
          "[validation][templates][hunt]") {
    for (const auto& [source, column] : std::vector<std::pair<std::string, std::uint32_t>>{
             {"a: type == std::pair<int,,int>;\n", 26},
             {"a: type == std::pair<,int>;\n", 22},
             {"main: () = { v := std::max<int,,>(1, 2); }\n", 32},
             {"main: () = { v: std::vector<std::pair<,int>> = (); }\n", 39}}) {
        CAPTURE(source);
        const auto result = translates(source);
        REQUIRE(result.diagnostics.size() == 1);
        CHECK(result.diagnostics.front().code == "empty-template-argument");
        CHECK(result.diagnostics.front().span.begin.column == column);
    }
    CHECK(translates("a: type == std::pair<int, std::vector<int,>,>;\n"
                     "main: () = { v := std::max<int,>(1, 2); }\n").diagnostics.empty());
}

namespace {

// Whether `source` is rejected with one diagnostic, `code` at `line`:`column`.
auto rejects_once(const std::string& source, std::string_view code, std::uint32_t line,
                  std::uint32_t column) -> bool {
    const auto result = translates(source);
    for (const auto& issue : result.diagnostics) {
        UNSCOPED_INFO(issue.span.begin.line << ':' << issue.span.begin.column << ' '
                      << issue.code << ": " << issue.message);
    }
    return result.diagnostics.size() == 1 && result.diagnostics.front().code == code &&
        result.diagnostics.front().span.begin.line == line &&
        result.diagnostics.front().span.begin.column == column;
}

}

TEST_CASE("a local with an empty initializer is reported once, at its '=' or ':='",
          "[validation][recovery][hunt]") {
    CHECK(rejects_once("main: () = {\n    x: int = ;\n    y := x;\n}\n",
                       "missing-initializer", 2, 12));
    CHECK(rejects_once("main: () = {\n    x := ;\n    y := x;\n}\n",
                       "missing-initializer", 2, 7));
}

TEST_CASE("an object with an empty initializer is reported once, at the '=', in every scope",
          "[validation][recovery][hunt]") {
    CHECK(rejects_once("c: int = ;\nmain: () = { }\n", "missing-initializer", 1, 8));
    CHECK(rejects_once("n: namespace = {\n    b: int = ;\n    c: int = 1;\n}\n",
                       "missing-initializer", 2, 12));
    CHECK(rejects_once("t: type = {\n    b: int = ;\n    c: int = 1;\n}\n",
                       "missing-initializer", 2, 12));
    CHECK(rejects_once("e: @enum type = {\n    a;\n    b := ;\n    c := 2;\n}\n",
                       "missing-initializer", 3, 8));
}

TEST_CASE("a member followed by a second ';' is an empty declaration, as in a namespace",
          "[validation][recovery][hunt]") {
    CHECK(rejects_once("t: type = {\n    f: (this) -> int = 3;;\n}\n", "empty-declaration", 2,
                       26));
    CHECK(rejects_once("t: type = {\n    f: (this) -> std::function<int()> = :() -> int = 3;;\n}\n",
                       "empty-declaration", 2, 56));
    CHECK(rejects_once("t: type = {\n    g: () = { };\n}\n", "empty-declaration", 2, 16));
    CHECK(rejects_once("t: type = {\n    u: type = { };\n}\n", "empty-declaration", 2, 18));
    CHECK(rejects_once("t: type = {\n    n: int = 2;;\n}\n", "empty-declaration", 2, 16));
}

TEST_CASE("a parenthesis left open in an expression is reported at it",
          "[validation][recovery][hunt]") {
    CHECK(rejects_once("main: () = {\n    x := 1;\n    if (x > 0 {\n        x = 2;\n    }\n}\n",
                       "unmatched-open-parenthesis", 3, 8));
    // A closer of the other kind is reported at it.
    CHECK(rejects_once("main: () = {\n    v: std::vector<int> = ();\n    x := v[(1 + 2];\n}\n",
                       "mismatched-closer", 3, 18));
    // A closed group holds the error.
    CHECK(rejects_once("main: () = {\n    x := (1 + );\n}\n", "incomplete-expression", 2, 13));
}

TEST_CASE("after a lexical error only the lexical errors are reported",
          "[validation][recovery][hunt]") {
    CHECK(rejects_once("main: () = {\n    s := \"hello;\n    std::cout << s;\n}\n", "lexer", 2, 10));
    CHECK(rejects_once("f: () = {\n    x: int;\n    std::cout << x;\n}\n"
                       "g: () = {\n    s := \"abc;\n}\n", "lexer", 6, 10));
    CHECK(rejects_once("main: () = {\n    r := R\"x(text)y\";\n    std::cout << r;\n}\n",
                       "lexer", 2, 10));
}

TEST_CASE("a block comment left open in a declaration is reported",
          "[validation][recovery][hunt]") {
    const auto result = translates("main: () = {\n    /* open\n    x := 1;\n}\n");
    REQUIRE(result.diagnostics.size() == 1);
    CHECK(result.diagnostics.front().message == "block comment is missing its closing */");
    CHECK(result.diagnostics.front().span.begin.line == 2);
}

TEST_CASE("a function body that begins with a statement keyword suggests a block",
          "[validation][functions][hunt]") {
    CHECK(rejects_once("f: () = for (1, 2) do (x) std::cout << x;\n",
                       "statement-as-initializer", 1, 9));
    CHECK(translates("f: () = for (1, 2) do (x) std::cout << x;\n").diagnostics.front().message ==
          "'for' begins a statement, not an expression - a function body of statements is a "
          "block, as in '= { for ... }'");
    CHECK(rejects_once("f: () = {\n    g := :() = if true { };\n}\n",
                       "statement-as-initializer", 2, 16));
}

TEST_CASE("a passing marker before a value names the marker", "[validation][hunt]") {
    const auto source = std::string{"f: (move x: int) = { }\n"
                                    "main: () = {\n    f(move 3);\n}\n"};
    CHECK(rejects_once(source, "argument-passing", 3, 7));
    CHECK(translates(source).diagnostics.front().message ==
          "'move' must be followed by a name or expression that names an object");
    CHECK(rejects_once("g: (out x: int) = { x = 1; }\nmain: () = g(out 3);\n",
                       "argument-passing", 2, 14));
    CHECK(rejects_once("h: (a: int, forward x: int) = { }\nmain: () = h(1, forward \"s\");\n",
                       "argument-passing", 2, 17));
}

TEST_CASE("a moved argument that expands a pack inside it is rejected",
          "[validation][packs][hunt]") {
    const auto source = std::string{"g: (xs...: int) -> int = (xs + ...);\n"
                                    "f: (forward xs...: _) -> int = {\n"
                                    "    s := 1;\n    return g(move xs + s ...);\n}\n"};
    CHECK(rejects_once(source, "argument-passing", 4, 14));
    CHECK(translates(source).diagnostics.front().message ==
          "'move' marks the whole argument, so the pack expansion would be inside it - "
          "write '(move xs)' inside the expanded expression");
    CHECK_FALSE(translates("g: (xs...: int) -> int = (xs + ...);\n"
                           "f: (forward xs...: _) -> int = {\n"
                           "    s := 1;\n    return g((move xs) + s ...) + g(move xs...);\n}\n")
                    .has_errors());
}

TEST_CASE("a statement reports its first error only", "[validation][recovery][hunt]") {
    CHECK(rejects_once("main: () = {\n    throw 1;\n}\n", "throw-requires-parentheses", 2, 5));
    CHECK(rejects_once("main: () = {\n    a := 1;\n    p := a&;\n    x := a.*p;\n}\n",
                       "pointer-to-member-operator", 4, 11));
    // Statements on one line are counted apart.
    const auto two = translates("main: () = { throw 1; throw 2; }\n");
    CHECK(two.diagnostics.size() == 2);
}

TEST_CASE("a type operator without its operand is reported once",
          "[validation][recovery][hunt]") {
    auto options = cppfrontier::translation_options{};
    REQUIRE(options.experiments.enable("type-operators"));
    const auto result = cppfrontier::translator{}.translate_source("f: (x: int | ) = {}\n", options);
    REQUIRE(result.diagnostics.size() == 1);
    CHECK(result.diagnostics.front().code == "type-operator-single");
}

TEST_CASE("an inspect alternative without its ';' is reported once",
          "[validation][recovery][hunt]") {
    const auto source = [](std::string_view alternatives) {
        return "main: () = {\n    x := 1;\n    r := inspect x -> int {\n" +
            std::string{alternatives} + "    };\n    std::cout << r;\n}\n";
    };
    CHECK(rejects_once(source("        is 1 = 10\n        is _ = 20;\n"), "invalid-inspect", 4, 16));
    CHECK(rejects_once(source("        is 1 = 10;\n        is _ = 20\n"), "invalid-inspect", 5, 16));
    CHECK(rejects_once(source("        is 1 = x as int\n        is _ = 20;\n"), "invalid-inspect",
                       4, 21));
    CHECK(translates(source("        is 1 = x as int;\n        is _ = 20;\n")).diagnostics.empty());
}

TEST_CASE("an inspect that does not parse is reported inside it", "[validation][recovery][hunt]") {
    const auto source = [](std::string_view subject, std::string_view alternatives) {
        return "f: (x: int) -> int = {\n    return inspect " + std::string{subject} +
            " -> int {\n        " + std::string{alternatives} + "\n    };\n}\n";
    };
    CHECK(rejects_once(source("x", "is 1 = 2 +; is _ = 0;"), "incomplete-expression", 3, 18));
    CHECK(rejects_once(source("x", "is 1 = ; is _ = 0;"), "incomplete-expression", 3, 16));
    CHECK(rejects_once(source("x", "is = 1; is _ = 0;"), "invalid-inspect", 3, 12));
    CHECK(rejects_once(source("x", "is 1 = 0; is = 1;"), "invalid-inspect", 3, 22));
    CHECK(rejects_once(source("x +", "is _ = 0;"), "incomplete-expression", 2, 22));
    CHECK(rejects_once(source("x", "is 1 = inspect x -> int { is = 1; is _ = 2; }; is _ = 3;"),
                       "invalid-inspect", 3, 38));
    CHECK(rejects_once(source("x", "is 1 = 1; _ = 0;"), "invalid-inspect", 3, 19));
    CHECK(rejects_once(source("x", "is (1 = 1; is _ = 0;"), "invalid-inspect", 3, 9));
    CHECK(rejects_once(source("x", "is 1 = (1; is _ = 0;"), "invalid-inspect", 3, 28));
}

TEST_CASE("an == value without its ';' is reported once", "[validation][recovery][hunt]") {
    CHECK(rejects_once("T: type = {\n    s: int == 3\n}\n", "missing-semicolon", 2, 15));
    CHECK(rejects_once("T: type = {\n    s: int == inspect 3 -> int { is _ = 1; }\n}\n",
                       "missing-semicolon", 2, 44));
}

TEST_CASE("a contract left open is reported at its '('", "[validation][recovery][hunt]") {
    CHECK(rejects_once("f: (x: int) -> int\n    pre(x > 0\n= x;\nmain: () = { }\n",
                       "unmatched-open-parenthesis", 2, 8));
    CHECK(rejects_once("main: () = {\n    x := 1;\n    assert(x > 0;\n    y := 2;\n}\n",
                       "unmatched-open-parenthesis", 3, 11));
}

TEST_CASE("an invalid parameter is reported at it", "[validation][recovery][hunt]") {
    CHECK(rejects_once("f: (in x: int, inout) = { }\n", "invalid-parameter-declaration", 1, 16));
    CHECK(rejects_once("f: (a, , b) = { }\n", "invalid-parameter-declaration", 1, 8));
    // A parameter named after a passing style needs a passing style first.
    CHECK(rejects_once("f: (x: int, forward: bool) = { }\n", "invalid-parameter-declaration", 1,
                       13));
    CHECK(translates("f: (x: int, forward: bool) = { }\n").diagnostics.front().message ==
          "'forward' begins a parameter as its passing style - a parameter named 'forward' "
          "takes its passing style first, as in 'in forward: bool'");
    CHECK(rejects_once("g := :(out: std::vector<int>) = 0;\n", "invalid-parameter-declaration", 1,
                       8));
    CHECK(!translates("f: (in forward: bool, copy out: int) = { }\n").has_errors());
    // A named return value is 'out'.
    CHECK(translates("f: () -> (move: int) = { move = 1; }\n").diagnostics.front().message ==
          "'move' begins a parameter as its passing style - a parameter named 'move' "
          "takes its passing style first, as in 'out move: int'");
    CHECK(!translates("f: () -> (out move: int) = { move = 1; }\n").has_errors());
}

TEST_CASE("a statement parameter is not an alias", "[validation][recovery][hunt]") {
    CHECK(rejects_once("main: () = {\n    (n :== 3) { std::cout << n; }\n}\n",
                       "statement-parameter-declaration", 2, 8));
    CHECK(rejects_once("main: () = {\n    (n: int == 3) { std::cout << n; }\n}\n",
                       "statement-parameter-declaration", 2, 7));
}

TEST_CASE("a declared name is not qualified", "[validation][recovery][hunt]") {
    CHECK(rejects_once("main: () = {\n    std::x := 1;\n}\n", "qualified-declaration-name", 2, 5));
    CHECK(rejects_once("T: type = {\n    a::b: int = 0;\n}\n", "qualified-declaration-name", 2, 5));
    CHECK(rejects_once("f: (std::x: int) = { }\n", "qualified-declaration-name", 1, 5));
    // A line that declares a qualified name is Cpp2, not a Cpp1 line.
    CHECK(rejects_once("a: namespace = { }\na::b: namespace = { }\n",
                       "qualified-declaration-name", 2, 1));
    CHECK(rejects_once("a::t: type = { }\n", "qualified-declaration-name", 1, 1));
    CHECK(rejects_once("a::x := 1;\n", "qualified-declaration-name", 1, 1));
    CHECK(rejects_once("a: namespace = { }\na::f: () -> int = 6;\n", "qualified-declaration-name",
                       2, 1));
    CHECK(rejects_once("a: namespace = { }\na::x: int = 3;\n", "qualified-declaration-name", 2, 1));
    // A line that continues a Cpp1 line ending in `?` is Cpp1.
    CHECK(!translates("namespace a { int x = 1; }\nint y = 2;\nint z = true ?\n  a::x : y;\n"
                      "main: () = std::cout << z;\n").has_errors());
    CHECK(rejects_once("a::t: <T> type = { }\n", "qualified-declaration-name", 1, 1));
    CHECK(rejects_once("f: (x::y) = { }\n", "invalid-parameter-declaration", 1, 5));
    CHECK(rejects_once("main: () = {\n    for (1, 2) do (a::b) { }\n}\n",
                       "invalid-for-parameter", 2, 19));
}

TEST_CASE("a namespace declares no base", "[validation][hunt]") {
    CHECK(rejects_once("N: namespace = {\n    this: int = 1;\n}\n", "invalid-base", 2, 5));
    // `this := x` declares a base too.
    CHECK(rejects_once("b: type = { }\nthis := b();\n", "invalid-base", 2, 1));
    CHECK(rejects_once("b: type = { }\nf: () = {\n    this := b();\n}\n", "invalid-base", 3, 5));
}

TEST_CASE("a statement parameter is not named this or that", "[validation][hunt]") {
    CHECK(rejects_once("f: () = { (this := 1) { } }\n", "statement-parameter-declaration", 1, 12));
    CHECK(rejects_once("f: () = { (copy that: int = 1) while false { } }\n",
                       "statement-parameter-declaration", 1, 17));
}

TEST_CASE("the wildcard '_' is only the last part of a using-directive", "[validation][hunt]") {
    CHECK(rejects_once("M: namespace = { }\nusing M::_::_;\n", "invalid-using-declaration", 2, 1));
    CHECK(rejects_once("M: namespace = { }\nusing M :: _ :: x;\n", "invalid-using-declaration", 2, 1));
    CHECK(rejects_once("using _::x;\n", "invalid-using-declaration", 1, 1));
    CHECK(rejects_once("using ::_;\n", "invalid-using-declaration", 1, 1));
    CHECK(rejects_once("main: () = {\n    using M::_::x;\n}\n", "invalid-using-declaration", 2, 5));
    CHECK(rejects_once("M: namespace = { }\nA: namespace == M::_;\n", "invalid-namespace-alias", 2, 17));
    CHECK(rejects_once("M: namespace = { }\nA: namespace == M :: _;\n", "invalid-namespace-alias", 2, 17));
    CHECK(rejects_once("A: namespace == _;\n", "invalid-namespace-alias", 1, 17));
}

TEST_CASE("a deduced object that calls itself in its initializer is diagnosed", "[validation][hunt]") {
    CHECK(translates("main: () = { h := h(2); }\n").has_errors());
    CHECK(translates("h := h(2);\n").has_errors());
}

TEST_CASE("a file that is only an unterminated block comment translates", "[validation][hunt]") {
    // No line is code, so the comment opens no code line.
    CHECK_FALSE(translates("/* x\n").has_errors());
    CHECK_FALSE(translates("/*/ x").has_errors());
}

TEST_CASE("a using-declaration found through a cycle of using-directives ends its lookup",
          "[validation][hunt]") {
    // `K::K` looks in M, whose using-declaration names `K::K` again; the Cpp1
    // compiler reports that `K` declares no `K`.
    CHECK_FALSE(translates("M: namespace = { using K::K; }\nK: namespace = { using M::_; }\n")
                    .has_errors());
    CHECK_FALSE(translates("K: namespace = { using M::_; }\nM: namespace = { using K::K; }\n")
                    .has_errors());
}

TEST_CASE("a '{' after a declared type is missing its '='", "[validation][recovery][hunt]") {
    CHECK(rejects_once("f: (x: int) -> int {\n    return x;\n}\n", "missing-equal-before-body", 1, 20));
    CHECK(rejects_once("x: int { 1 };\n", "missing-equal-before-body", 1, 8));
    CHECK(rejects_once("f: () = {\n    y: int { 2 };\n}\n", "invalid-declaration-initializer", 2, 12));
}

TEST_CASE("a Cpp1 local declaration is named as one", "[validation][recovery][hunt]") {
    const auto message = [](std::string_view statement) {
        const auto result = translates("main: () = {\n    " + std::string{statement} + "\n}\n");
        return result.diagnostics.size() == 1 ? result.diagnostics.front().message : "";
    };
    CHECK(message("int y = 3;") == "to define a variable y of type int, write 'y: int = 3'");
    CHECK(message("int y;") == "to define a variable y of type int, write 'y: int = /* initializer */'");
    CHECK(message("std::string s(\"a\");") ==
          "to define a variable s of type std::string, write 's: std::string = /* initializer */'");
    CHECK(message("auto y = 3;") ==
          "to define a variable y with deduced type, write 'y := 3'");
    CHECK(message("retrun y;") == "invalid statement expression - did you mean 'return'?");
    // A call, a member access or a following operator is not a Cpp1 declaration.
    CHECK(message("std::cout f() << 1;") == "invalid statement expression");
    CHECK(message("v.size size();") == "invalid statement expression");
    CHECK(message("f(1)\n    g(2);") ==
          "unexpected text 'g' after an expression - is an operator or ';' missing?");
    CHECK(message("f(1)\n    x = 2;") ==
          "unexpected text 'x' after an expression - is an operator or ';' missing?");
    CHECK(message("f(1) g;") ==
          "unexpected text 'g' after an expression - is an operator or ';' missing?");
    CHECK(message("std::string s;") ==
          "to define a variable s of type std::string, write 's: std::string = /* initializer */'");
    CHECK(message("std::vector<int> v;") == "to define a variable v of type std::vector<int>, "
                                            "write 'v: std::vector<int> = /* initializer */'");
    CHECK(message("std::array<int, 3> a{};") == "to define a variable a of type std::array<int, 3>, "
                                               "write 'a: std::array<int, 3> = /* initializer */'");
}

TEST_CASE("a Cpp1 declaration with specifiers or a declarator is named with its Cpp2 spelling",
          "[validation][recovery][hunt]") {
    const auto message = [](std::string_view statement) {
        const auto result = translates("S: type = { }\nmain: () = {\n    " + std::string{statement} +
                                       "\n}\n");
        for (const auto& issue : result.diagnostics) UNSCOPED_INFO(issue.message);
        return result.diagnostics.size() == 1 && result.diagnostics.front().code == "cpp1-declaration"
            ? result.diagnostics.front().message : "";
    };
    CHECK(message("const int c = 1;") ==
          "to define a variable c of type const int, write 'c: const int = 1'");
    CHECK(message("static int c = 1;") ==
          "to define a variable c of type int, write 'static c: int = 1'");
    CHECK(message("constexpr int c = 1;") ==
          "to define a compile-time constant c of type int, write 'c: int == 1'");
    const auto binding = std::string{"a structured binding is Cpp1 - declare one object, as "
                                     "'value := /* initializer */', and use its elements"};
    CHECK(message("auto [a, b] = std::pair(1, 2);") == binding);
    CHECK(message("const auto& [a, b] = std::pair(1, 2);") == binding);
    CHECK(message("auto&& [a, b]{std::pair(1, 2)};") == binding);
    CHECK(rejects_once("main: () = {\n    static auto [a, b] = std::pair(1, 2);\n}\n",
                       "cpp1-declaration", 2, 5));
    CHECK(message("constexpr auto c = 1;") ==
          "to define a compile-time constant c with deduced type, write 'c :== 1'");
    CHECK(message("int* p = nullptr;") ==
          "to define a variable p of type *int, write 'p: *int = nullptr'");
    CHECK(message("S* p;") == "to define a variable p of type *S, write 'p: *S = /* initializer */'");
    CHECK(message("std::string const* p;") ==
          "to define a variable p of type *const std::string, "
          "write 'p: *const std::string = /* initializer */'");
    CHECK(message("const std::string* const p = nullptr;") ==
          "to define a variable p of type const *const std::string, "
          "write 'p: const *const std::string = nullptr'");
    CHECK(message("auto& r = s;") ==
          "to define a variable r with deduced type, write 'r := /* initializer */' - Cpp2 has no "
          "reference variables; to refer to an object, take its address, as 'r := obj&'");
    CHECK(message("std::string const& r = s;") ==
          "to define a variable r of type const std::string, write 'r: const std::string = "
          "/* initializer */' - Cpp2 has no reference variables; to refer to an object, take its "
          "address, as 'r: *const std::string = obj&'");
    CHECK(message("int a[3] = {};") ==
          "C-style arrays are not allowed - to define an array a, write "
          "'a: std::array<int, 3> = /* initializer */'");
    CHECK(message("std::vector<int>::iterator it;") ==
          "to define a variable it of type std::vector<int>::iterator, "
          "write 'it: std::vector<int>::iterator = /* initializer */'");
    CHECK(message("int f(int x) { return x; }") ==
          "to define a function f, write 'f: (/* parameters */) -> int = { ... }'");
    CHECK(message("void f() { }") == "to define a function f, write 'f: (/* parameters */) = { ... }'");
    CHECK(message("auto f() -> int { return 1; }") ==
          "to define a function f, write 'f: (/* parameters */) -> _ = { ... }'");
    // A statement of other operators, a dereference assigned and Cpp2
    // declarations are none.
    const auto valid = [](std::string_view statement) {
        const auto result = translates("main: () = {\n    a := 1;\n    p := a&;\n    " +
                                       std::string{statement} + "\n}\n");
        for (const auto& issue : result.diagnostics) UNSCOPED_INFO(issue.message);
        return result.diagnostics.empty();
    };
    CHECK(valid("p* = 2;"));
    CHECK(valid("a = a * a;"));
    CHECK(valid("static b: const int = 1;"));
    CHECK(valid("std::cout << a << p*;"));
    CHECK(valid("_ = a is int;"));
    // A Cpp1 declaration in a type or namespace body, and the member after it.
    CHECK(rejects_once("S: type = {\n    int x = 1;\n    y: int = 2;\n}\n", "cpp1-declaration", 2, 5));
    CHECK(rejects_once("N: namespace = {\n    std::string f() { return \"\"; }\n}\n",
                       "cpp1-declaration", 2, 5));
    CHECK(rejects_once("S: type = {\n    public S* next;\n}\n", "cpp1-declaration", 2, 12));
}

TEST_CASE("a Cpp1 class or enumeration in Cpp2 code is named with its Cpp2 spelling",
          "[validation][recovery][hunt]") {
    const auto message = [](std::string_view scope, std::string_view declaration) {
        const auto result = translates(std::string{scope} + " = {\n    " +
                                       std::string{declaration} + "\n    y: int = 1;\n}\n");
        for (const auto& issue : result.diagnostics) UNSCOPED_INFO(issue.message);
        return result.diagnostics.size() == 1 && result.diagnostics.front().code == "cpp1-declaration"
            ? result.diagnostics.front().message : "";
    };
    const auto type = std::string{"to define a type inner, write 'inner: type = { /* body */ }'"};
    for (const auto* scope : {"S: type", "N: namespace", "f: ()"}) {
        CAPTURE(scope);
        CHECK(message(scope, "struct inner { int q; };") == type);
        CHECK(message(scope, "class inner : public base { int q; };") == type);
        CHECK(message(scope, "class inner final { };") == type);
        CHECK(message(scope, "struct inner;") == type);
        CHECK(message(scope, "enum class E : int { a };") ==
              "to define an enumeration E, write 'E: @enum type = { /* enumerators */ }'");
        CHECK(message(scope, "enum E { a, b };") ==
              "to define an enumeration E, write 'E: @enum type = { /* enumerators */ }'");
        CHECK(message(scope, "union U { int a; float b; };") ==
              "to define a union U, write 'U: @union type = { /* alternatives */ }'");
    }
    // The escaped names `class` and `struct` declare and name Cpp2 objects.
    const auto result = translates("main: () = {\n    class := 1;\n    struct: int = class;\n"
                                   "    struct = class + 1;\n}\n");
    for (const auto& issue : result.diagnostics) UNSCOPED_INFO(issue.message);
    CHECK(result.diagnostics.empty());
}

TEST_CASE("a Cpp1 parameter is named with its Cpp2 spelling", "[validation][recovery][hunt]") {
    const auto message = [](const std::string& source) {
        const auto result = translates(source);
        for (const auto& issue : result.diagnostics) UNSCOPED_INFO(issue.message);
        return result.diagnostics.size() == 1 ? result.diagnostics.front().message : "";
    };
    CHECK(message("f: (int x) = { }\n") == "to declare a parameter x, write 'x: int'");
    CHECK(message("f: (const std::string& s) = { }\n") ==
          "to declare a parameter s, write 's: std::string'");
    CHECK(message("f: (std::vector<int>& v) = { }\n") ==
          "to declare a parameter v, write 'inout v: std::vector<int>'");
    CHECK(message("f: (std::string&& s) = { }\n") ==
          "to declare a parameter s, write 'move s: std::string'");
    CHECK(message("f: (x: int, int* p = nullptr) = { }\n") ==
          "to declare a parameter p, write 'p: *int = nullptr'");
    CHECK(message("f: (inout int x) = { }\n") == "to declare a parameter x, write 'inout x: int'");
    CHECK(message("main: () = {\n    g := :(int x) = x;\n}\n") ==
          "to declare a parameter x, write 'x: int'");
    CHECK(rejects_once("main: () = {\n    try { } catch (const std::exception& e) { }\n}\n",
                       "cpp1-declaration", 2, 20));
    CHECK(message("main: () = {\n    try { } catch (...) { }\n}\n") ==
          "a catch-all is written 'catch (_)'");
}

TEST_CASE("Cpp1 typedef, switch and goto are reported", "[validation][recovery][hunt]") {
    CHECK(rejects_once("main: () = {\n    typedef int* P;\n    p: P = nullptr;\n}\n",
                       "cpp1-declaration", 2, 5));
    CHECK(translates("main: () = {\n    typedef int* P;\n}\n").diagnostics.front().message ==
          "'typedef' is Cpp1; a Cpp2 type alias is written 'P: type == *int;'");
    CHECK(rejects_once("main: () = {\n    x := 1;\n    switch (x) { case 1: x = 2; default: break; }\n"
                       "    x = 3;\n}\n", "cpp1-statement", 3, 5));
    CHECK(rejects_once("main: () = {\n    goto end;\n    x := 1;\n    x = 2;\n}\n",
                       "cpp1-statement", 2, 5));
}

TEST_CASE("a metafunction's place and separators are reported", "[validation][recovery][hunt]") {
    CHECK(rejects_once("S: @value, @ordered type = { x: int = 0; }\n", "unexpected-metafunction", 1, 10));
    CHECK(translates("S: @value, @ordered type = { x: int = 0; }\n").diagnostics.front().message ==
          "metafunctions are separated by spaces, not ',', as in 'x: @a @b type'");
    CHECK(rejects_once("S: @ type = { }\n", "missing-metaclass", 1, 6));
    CHECK(rejects_once("@value S: type = { x: int = 0; }\nmain: () = { }\n",
                       "unexpected-metafunction", 1, 1));
    CHECK(translates("S: @value @ordered type = { x: int = 0; }\n").diagnostics.empty());
    // A metafunction after one whose arguments end in '>>' or '> >'.
    CHECK(translates("E: @enum<std::make_unsigned_t<int>> @print type = { a; }\n").diagnostics.empty());
    CHECK(translates("E: @enum<std::make_unsigned_t<int> > @print type = { a; }\n").diagnostics.empty());
}

TEST_CASE("a Cpp1 for loop is named with its Cpp2 spelling", "[validation][recovery][hunt]") {
    const auto message = [](std::string_view statement) {
        const auto result = translates("main: () = {\n    v: std::vector<int> = ();\n    " +
                                       std::string{statement} + "\n    x := 1;\n    x = 2;\n}\n");
        for (const auto& issue : result.diagnostics) UNSCOPED_INFO(issue.message);
        return result.diagnostics.size() == 1 && result.diagnostics.front().code == "cpp1-for"
            ? result.diagnostics.front().message : "";
    };
    const auto counted = std::string{
        "a Cpp1 'for (init; condition; step)' loop is written with a statement parameter and a "
        "'next' clause, as '(copy i := 0) while i < n next i++ { ... }'"};
    CHECK(message("for (int i = 0; i < 3; i++) { v.push_back(i); }") == counted);
    CHECK(message("for (;;) { break; }") == counted);
    CHECK(message("for (auto x : v) { std::cout << x; }") ==
          "a range 'for' is written 'for v do (x) { ... }'");
    CHECK(message("for (x : v) { }") == "a range 'for' is written 'for v do (x) { ... }'");
    CHECK(message("for (const auto& [a, b] : v) { }") ==
          "a range 'for' is written 'for v do (x) { ... }'");
    CHECK(rejects_once("main: () = {\n    for (int i = 0; i < 3; i++) { }\n}\n", "cpp1-for", 2, 9));
    // A typed value's `:` begins an operand.
    CHECK(translates("main: () = {\n    for (:std::vector<int> = (1, 2)) do (x) { _ = x; }\n}\n")
              .diagnostics.empty());
}

TEST_CASE("a Cpp1 new expression is reported", "[validation][recovery][hunt]") {
    CHECK(rejects_once("main: () = {\n    p := new int(1);\n}\n", "cpp1-new", 2, 10));
    CHECK(rejects_once("main: () = {\n    p := new std::string[3];\n}\n", "cpp1-new", 2, 10));
    // `new` is a name otherwise.
    CHECK(translates("S: type = { public new: int = 1; g: (this) -> int = new; }\n"
                     "main: () = {\n    p := unique.new<int>(1);\n    q := new<int>(2);\n"
                     "    s: S = ();\n    _ = s.new + p* + q*;\n}\n")
              .diagnostics.empty());
}

TEST_CASE("a template parameter is a name before its ':' or '='", "[validation][recovery][hunt]") {
    CHECK(rejects_once("f: <T type> () = { }\n", "invalid-template-parameter", 1, 7));
    CHECK(rejects_once("f: <(T)> () = { }\n", "invalid-template-parameter", 1, 5));
    CHECK(rejects_once("f: <> () = { }\nmain: () = { }\n", "empty-template-parameter-list", 1, 4));
    CHECK(rejects_once("f: <T,,U> () = { }\n", "invalid-template-parameter", 1, 7));
    CHECK(rejects_once("f: <,T> () = { }\n", "invalid-template-parameter", 1, 5));
    CHECK(rejects_once("f: <T = > () = { }\n", "empty-default-argument", 1, 7));
    CHECK(rejects_once("f: <N: int = , U> () = { }\n", "empty-default-argument", 1, 12));
    CHECK(rejects_once("f: <N := > () = { }\n", "empty-default-argument", 1, 7));
    CHECK(rejects_once("f: <:= 3> () = { }\n", "invalid-template-parameter", 1, 5));
    CHECK(rejects_once("f: <T: type...> () = { }\n", "parameter-pack-type", 1, 8));
    CHECK(rejects_once("f: <N: int...> () = { }\n", "parameter-pack-type", 1, 8));
    CHECK(rejects_once("f: <N: auto> () = { }\n", "cpp1-auto-type", 1, 8));
    CHECK(translates("f: <T,> () = { }\nmain: () = { }\n").diagnostics.empty());
    CHECK(translates("f: <Ts...: type, N: int = 3, U: std::vector<int> = std::vector<int>> () = { }\n"
                     "main: () = { }\n").diagnostics.empty());
}

TEST_CASE("a function has one parameter list", "[validation][recovery][hunt]") {
    CHECK(rejects_once("f: (x) () = { }\n", "missing-equal-before-body", 1, 8));
    CHECK(rejects_once("f: () -> int (x) = 1;\n", "missing-equal-before-body", 1, 14));
    CHECK(rejects_once("T: type = {\n    f: (this) (x) = { }\n}\n", "missing-equal-before-body", 2, 15));
}

TEST_CASE("a '>>' closes only the lists its type opens", "[validation][recovery][hunt]") {
    CHECK(rejects_once("v: std::vector<int>> = ();\n", "unexpected-type-token", 1, 19));
    CHECK(rejects_once("f: (x: std::map<int, int>>) = { }\n", "unexpected-type-token", 1, 25));
    CHECK(translates("v: std::vector<std::vector<int>> = ();\nmain: () = { }\n").diagnostics.empty());
}

TEST_CASE("a stray ')' does not end a declaration's braces", "[validation][recovery][hunt]") {
    const auto result = translates(
        "f: () = {\n    x := 1;\n    _ = x is decltype.x);\n}\nmain: () = { }\n");
    REQUIRE_FALSE(result.diagnostics.empty());
    CHECK(result.diagnostics.front().span.begin.line == 3);
    CHECK(std::none_of(result.diagnostics.begin(), result.diagnostics.end(), [](const auto& value) {
        return value.code == "unmatched-close-brace" || value.code == "unterminated-block";
    }));
}

TEST_CASE("a condition and a next clause are not empty", "[validation][recovery][hunt]") {
    CHECK(rejects_once("f: () = {\n    if { }\n}\n", "missing-condition", 2, 8));
    CHECK(rejects_once("f: () = {\n    x := true;\n    if x { } else if { }\n}\n",
                       "missing-condition", 3, 22));
    CHECK(rejects_once("f: () = {\n    while { }\n}\n", "missing-condition", 2, 11));
    CHECK(rejects_once("f: () = {\n    do { } while;\n}\n", "missing-condition", 2, 17));
    CHECK(rejects_once("f: () = {\n    x := true;\n    while x next { }\n}\n",
                       "missing-next-expression", 3, 13));
    CHECK(rejects_once("f: () = {\n    x := true;\n    do { } next while x;\n}\n",
                       "missing-next-expression", 3, 12));
}

TEST_CASE("a for loop has a range", "[validation][recovery][hunt]") {
    CHECK(rejects_once("f: () = {\n    for do (i) { }\n}\n", "missing-range", 2, 9));
}

TEST_CASE("a function declaration without a body ends with ';'", "[validation][recovery][hunt]") {
    CHECK(rejects_once("I: @interface type = {\n    f: (this) -> int\n}\n", "missing-semicolon", 2, 18));
    CHECK(rejects_once("f: () -> int\nmain: () = { }\n", "unexpected-type-token", 2, 1));
    CHECK(rejects_once("f: (x: int) x;\n", "missing-equal-before-body", 1, 13));
}

TEST_CASE("generated code is not reported invalid after a syntax error",
          "[validation][recovery][hunt]") {
    CHECK(rejects_once("U: @union type = {\n    a: int;\n    b: ;\n}\nmain: () = { }\n",
                       "type-scope-object-requires-type", 3, 5));
}

TEST_CASE("a member declaration declares one name", "[validation][recovery][hunt]") {
    CHECK(rejects_once("T: type = {\n    a, b: int;\n    c: int = 0;\n}\n", "top-level-comma", 2, 6));
    CHECK(rejects_once("E: @enum type = {\n    a, b;\n}\n", "top-level-comma", 2, 6));
}

TEST_CASE("a metafunction on an object is reported once", "[validation][recovery][hunt]") {
    CHECK(rejects_once("x: @copy_constructible int = 0;\n", "metafunction-requires-type", 1, 4));
}

TEST_CASE("a parameter's '=' is followed by its default", "[validation][recovery][hunt]") {
    CHECK(rejects_once("f: (x: int = ) = { }\n", "empty-default-argument", 1, 12));
    CHECK(rejects_once("f: (x := ) = { }\n", "empty-default-argument", 1, 7));
    CHECK(rejects_once("f: () = {\n    g := :(x: int = ) = x;\n}\n", "empty-default-argument", 2, 19));
}

TEST_CASE("a declaration with a syntax error gets no flow diagnostics",
          "[validation][recovery][hunt]") {
    CHECK(rejects_once("f: (out x: int) = {\n    x = ;\n}\n", "incomplete-expression", 2, 7));
    CHECK(rejects_once("f: (c: bool) = {\n    x: int;\n    if c x = 1;\n    _ = x;\n}\n",
                       "unbraced-body", 3, 10));
}

TEST_CASE("a 'do' body without 'while' is reported once, after the body",
          "[validation][recovery][hunt]") {
    CHECK(rejects_once("main: () = {\n    do { }\n}\n", "expected-do-while", 3, 1));
    CHECK(rejects_once("main: () = {\n    x := 1;\n    do { } x = 2;\n}\n",
                       "expected-do-while", 3, 12));
}

TEST_CASE("a statement parameter's initializer is checked as an expression",
          "[validation][recovery][hunt]") {
    CHECK(rejects_once("main: () = {\n    (x: int = { return 1; }) { }\n}\n",
                       "object-initializer-not-expression", 2, 6));
    CHECK(rejects_once("main: () = {\n    (x: int = { 1 }) { }\n}\n", "braced-list", 2, 15));
    CHECK(rejects_once("main: () = {\n    a := 1;\n    (x := a a) { }\n}\n",
                       "juxtaposed-operands", 3, 13));
    CHECK_FALSE(cppfrontier::translator{}.translate_source(
        "main: () = {\n    (copy v: std::vector<int> = (1, 2, 3)) v.push_back(4);\n}\n")
        .has_errors());
}

TEST_CASE("a typed value after a complete operand is juxtaposed, at its ':'",
          "[validation][expressions][hunt]") {
    CHECK(rejects_once("main: () = {\n    a := 1;\n    b := a~ :int = 6;\n}\n",
                       "juxtaposed-operands", 3, 13));
    CHECK(rejects_once("main: () = {\n    a := 1;\n    b := a++ :int = 6;\n}\n",
                       "juxtaposed-operands", 3, 14));
    CHECK(rejects_once("main: () = {\n    a := 1;\n    _ = a~ :int = 6;\n}\n",
                       "juxtaposed-operands", 3, 12));
    CHECK(rejects_once("main: () = {\n    a := 1;\n    b := (a) :int = 6;\n}\n",
                       "incomplete-expression", 3, 14));
    // A `*` in a type is no operator before a function expression.
    CHECK(rejects_once("f: (i: int) -> int = i;\nmain: () = {\n    p: * :(i: int) -> int = f&;\n}\n",
                       "unexpected-type-token", 3, 10));
}

TEST_CASE("an expression problem after a joined token is reported at its token",
          "[validation][expressions][hunt]") {
    // The lexer reads `>=` and `>>` as one token, the expression parser as two.
    CHECK(rejects_once("f: (a: bool, b: int) = { }\nmain: () = {\n    a := 1;\n    c := 2;\n"
                       "    f(a >= 1, c = 3);\n}\n", "chained-assignment", 5, 17));
    CHECK(rejects_once("main: () = {\n    a := 1;\n    x: bool = a >= 1 a;\n}\n",
                       "juxtaposed-operands", 3, 22));
    CHECK(rejects_once("main: () = {\n    a := 1;\n    static x: int = a >> 1 a;\n}\n",
                       "juxtaposed-operands", 3, 28));
    CHECK(rejects_once("main: () = {\n    a := 1;\n    x := 0..<a + (a >= 3) a;\n}\n",
                       "juxtaposed-operands", 3, 27));
}

TEST_CASE("a problem in a parenthesized operand is reported inside it",
          "[validation][expressions][hunt]") {
    const auto in_body = [](const std::string& statement) {
        return "main: () = {\n    x := 1;\n    " + statement + "\n}\n";
    };
    CHECK(rejects_once(in_body("y := 1 + (x +);"), "incomplete-expression", 3, 17));
    CHECK(rejects_once(in_body("y := x + (2 * (x +));"), "incomplete-expression", 3, 22));
    CHECK(rejects_once(in_body("std::cout << (sizeof(x +));"), "incomplete-expression",
                       3, 28));
    CHECK(rejects_once(in_body("f(1 << (x +));"), "incomplete-expression", 3, 15));
    CHECK(rejects_once(in_body("y := x + [1];"), "bracket-operand", 3, 14));
}

TEST_CASE("a globally qualified name after an operand is juxtaposed",
          "[validation][expressions][ufcs][hunt]") {
    const auto in_body = [](const std::string& statement) {
        return "f: (x: int) -> int = x;\nmain: () = {\n    x := 1;\n    " + statement + "\n}\n";
    };
    CHECK(rejects_once(in_body("y := (x) ::f();"), "juxtaposed-operands", 4, 14));
    CHECK(rejects_once(in_body("y := 5 ::f();"), "juxtaposed-operands", 4, 12));
    CHECK(rejects_once(in_body("y := 5. ::f();"), "juxtaposed-operands", 4, 13));
    // `.` before `::` ends a number, so `5.::f()` is a UFCS call.
    CHECK_FALSE(translates(in_body("y := 5.::f() + x.::f();")).has_errors());
}

TEST_CASE("a problem in an interpolation is reported at its token",
          "[validation][interpolation][hunt]") {
    const auto in_body = [](const std::string& statement) {
        return "main: () = {\n    x := true;\n    y := 2;\n    " + statement + "\n}\n";
    };
    CHECK(rejects_once(in_body("s := \"a (x y)$\";"), "juxtaposed-operands", 4, 16));
    CHECK(rejects_once(in_body("s := \"a \\\"q\\\" (x \\\"z\\\" y)$\";"),
                       "juxtaposed-operands", 4, 22));
    CHECK(rejects_once(in_body("s := $R\"(a\n b (x y)$)\";"), "juxtaposed-operands", 5, 7));
    CHECK(rejects_once(in_body("s := \"(f(\\\"(x y)$\\\"))$\";"), "juxtaposed-operands", 4,
                       19));
    CHECK(rejects_once(in_body("s := \"(y * -1)$\";"), "misleading-postfix-spacing", 4, 14));
    // After a prefix operator, also `not`.
    CHECK(rejects_once(in_body("s := \"(not x y)$\";"), "juxtaposed-operands", 4, 18));
    CHECK(rejects_once(in_body("s := \"(-y x)$\";"), "juxtaposed-operands", 4, 15));
    CHECK_FALSE(translates(in_body("s := \"(not x)$ (-y)$ (!x)$\";")).has_errors());
    // No `;` ends an interpolation, except a function expression's body.
    CHECK(rejects_once(in_body("s := \"(y;)$\";"), "incomplete-expression", 4, 13));
    CHECK(rejects_once(in_body("s := $R\"((:int = 4;)$)\";"), "incomplete-expression", 4, 23));
    CHECK_FALSE(translates(in_body("s := \"(:() -> int = 5;())$\";")).has_errors());
    // In a literal whose capture or function expression is renamed, also after it.
    CHECK(rejects_once(in_body("f := :() -> std::string = \"(y$ y)$ (y y)$\";"),
                       "juxtaposed-operands", 4, 36));
    CHECK(rejects_once(in_body("s := \"(:() = 1;() + \\\"(x y)$\\\")$\";"),
                       "juxtaposed-operands", 4, 30));
    // Between two renames, at the literal's start.
    CHECK(rejects_once(in_body("s := \"(:() = 1;())$ (x y)$ (:() = 2;())$\";"),
                       "juxtaposed-operands", 4, 10));
    // Each check of an interpolation, after a function expression.
    CHECK(rejects_once(in_body("s := \"(:() = 1;())$ (static_cast<int>(y))$\";"), "cpp1-cast",
                       4, 26));
    CHECK(rejects_once(in_body("s := \"(:() = 1;())$ (y$)$\";"), "unsupported-capture", 4, 27));
}

TEST_CASE("a diagnostic quotes a capture as written", "[validation][captures][hunt]") {
    const auto message = [](const std::string& body) {
        const auto result = translates("main: () = {\n    x := 1;\n    " + body + "\n}\n");
        REQUIRE(result.diagnostics.size() == 1);
        return result.diagnostics.front().message;
    };
    CHECK(message("f := :() x$;") == "expected '=' before the function body 'x$'");
    CHECK(message("f := :() = { return 1 (x + 1)$; };") ==
          "unexpected text '(x + 1)$' after an expression - is an operator or ';' missing?");
}

TEST_CASE("a value template argument of a type is checked as an expression",
          "[validation][expressions][hunt]") {
    const auto in_type = [](const std::string& argument) {
        return "N: int == 3;\nmain: () = {\n    x: std::array<int, " + argument +
            "> = ();\n}\n";
    };
    CHECK(rejects_once(in_type("N * -1 + 5"), "misleading-postfix-spacing", 3, 26));
    CHECK(rejects_once(in_type("N& + 1"), "pointer-arithmetic", 3, 27));
    CHECK(rejects_once(in_type("(1, 2)"), "comma-operator", 3, 24));
    CHECK(rejects_once("N: int == 3;\nA: type == std::array<int, N * -1>;\n",
                       "misleading-postfix-spacing", 2, 30));
    CHECK(rejects_once("N: int == 3;\nf: <T: type = std::array<int, N * -1>> () = { }\n",
                       "misleading-postfix-spacing", 2, 33));
    for (const auto* argument : {"N * 2", "(N > 2) + 1", "std::max(N, 4)", "N", ":i32 = 3",
                                 "sizeof(int)"}) {
        INFO(argument);
        CHECK_FALSE(translates(in_type(argument)).has_errors());
    }
}

TEST_CASE("a postfix * or & spaced from its operand cannot precede a prefix-looking operator",
          "[validation][expressions][pointers]") {
    const auto code = std::string{"misleading-postfix-spacing"};
    const auto in_body = [](const std::string& statement) {
        return translates("f: (copy a: int, p: *int, q: **int) = {\n    " + statement + "\n}\n");
    };
    for (const auto* statement : {
             "x := a * -1;", "x := a * +1;", "x := a *-1;", "x := a * - 1;", "x := p * + +1;",
             "x := p * - -1;", "x := (p) * -1;", "x := (p*) * -1;", "x := f(p * -1);",
             "x := q * ** -1;", "x := p* * -1;", "x := a * *p;", "x := a * &a;", "x := a & &a;",
             "x := a & -a;", "x := a * ++a;", "x := a * ~a;", "x := \"(a * -1)$\";",
             "x := a /*c*/ * -1;", "a = a * -1;"}) {
        INFO(statement);
        CHECK(has_diagnostic(in_body(statement), code));
    }
    for (const auto* statement : {
             "x := a*-1;", "x := p* -1;", "x := p* - 1;", "x := p* - -1;", "x := p* + +1;",
             "x := a * (-1);", "x := a * (- -1);", "x := (p *) - 1;", "x := q** - 1;",
             "x := p* * a;", "x := a & (-a);", "x := a && -a;", "x := a * !a;", "a *= -1;",
             "x := p *;", "f(p *, 1);"}) {
        INFO(statement);
        CHECK_FALSE(has_diagnostic(in_body(statement), code));
    }
    // The first spaced operator of a run, also inside a joined `p*`.
    const auto run = in_body("x := q * ** -1;");
    REQUIRE_FALSE(run.diagnostics.empty());
    CHECK(run.diagnostics.front().span.begin.column == 12);
    const auto joined = in_body("x := p* * -1;");
    REQUIRE_FALSE(joined.diagnostics.empty());
    CHECK(joined.diagnostics.front().span.begin.column == 13);
    // The hint fits the token after the operator.
    const auto message = [&](const std::string& statement) {
        const auto result = in_body(statement);
        REQUIRE(result.diagnostics.size() == 1);
        return result.diagnostics.front().message;
    };
    const auto additive = [](const std::string& op, const std::string& meaning) {
        return "this '" + op + "' is a postfix " + meaning + " of the operand before it, not a "
            "binary '" + op + "' - to " + (op == "*" ? "multiply" : "take a bitwise and") +
            ", parenthesize the right operand, as 'a " + op + " (-b)'; otherwise remove the "
            "space before '" + op + "'";
    };
    const auto prefix = [](const std::string& op, const std::string& meaning) {
        return "this '" + op + "' is a postfix " + meaning + " of the operand before it, not a "
            "binary '" + op + "' - remove the space before '" + op + "'; to " +
            (op == "*" ? "multiply" : "take a bitwise and") + ", write the right operand with "
            "postfix operators, as 'a " + op + " p*'";
    };
    CHECK(message("x := a * -1;") == additive("*", "dereference"));
    CHECK(message("x := a & +a;") == additive("&", "address-of"));
    CHECK(message("x := a & ~a;") ==
          "this '&' is a postfix address-of of the operand before it, not a binary '&' - '~' "
          "is postfix in Cpp2, so to take a bitwise and with a complement, write 'a & b~'");
    CHECK(message("x := a * ~a;") ==
          "this '*' is a postfix dereference of the operand before it, not a binary '*' - '~' "
          "is postfix in Cpp2, so to multiply by a complement, write 'a * b~'");
    for (const auto* statement : {"x := a * *p;", "x := a * &a;",
                                  "x := a * ++a;", "x := a * --a;", "x := q * ** -1;",
                                  "x := \"(a * *p)$\";"}) {
        INFO(statement);
        CHECK(message(statement) == prefix("*", "dereference"));
    }
    CHECK(message("x := a & &a;") == prefix("&", "address-of"));
    // Before `...`, a `*` or `&` is postfix, so a spaced one does not fold.
    const auto fold = [](const std::string& body) {
        return translates("f: (xs...: _) = {\n    " + body + "\n}\n");
    };
    for (const auto* body : {"_ = (xs * ...);", "_ = (1 * ... * xs);", "_ = (xs & ...);",
                             "_ = (xs * ... * 1);"}) {
        INFO(body);
        CHECK(has_diagnostic(fold(body), code));
    }
    for (const auto* body : {"_ = (... * xs);", "_ = (xs* + ...);", "g(xs*...);",
                             "r := 1; (r *= ... *= xs);"}) {
        INFO(body);
        CHECK_FALSE(fold(body).has_errors());
    }
    CHECK(fold("_ = (xs * ...);").diagnostics.front().message ==
          "this '*' is a postfix dereference of the operand before it, not a binary '*' - "
          "remove the space before '*'; for a fold over '*', write '(... * xs)'");
    // With an initial value, the pack is folded alone.
    const auto suggestion = [&](const std::string& body) {
        const auto message = fold(body).diagnostics.front().message;
        return message.substr(message.find("write '") + 7);
    };
    CHECK(suggestion("_ = (xs * ... * 2);") == "(... * xs) * 2'");
    CHECK(suggestion("_ = (2 * ... * xs);") == "2 * (... * xs)'");
    // The operands are spaced as written.
    CHECK(suggestion("_ = (xs & ... & (1 + 2));") == "(... & xs) & (1 + 2)'");
    CHECK(suggestion("_ = (int(1) * ... * xs);") == "int(1) * (... * xs)'");
    CHECK(suggestion("_ = (xs * ... * a.b(1));") == "(... * xs) * a.b(1)'");
    // Of two names, the pack is the one declared as a pack parameter.
    const auto named = [](const std::string& body) {
        const auto message = translates("f: (k: int, xs...: int) = {\n    " + body + "\n}\n")
                                 .diagnostics.front().message;
        return message.substr(message.find("write '") + 7);
    };
    CHECK(named("_ = (k * ... * xs);") == "k * (... * xs)'");
    CHECK(named("_ = (xs * ... * k);") == "(... * xs) * k'");
    CHECK(named("g := :(j: int, ys...: int) -> int = (j * ... * ys);") == "j * (... * ys)'");
}

TEST_CASE("a suggestion quotes a capture as written", "[validation][captures][hunt]") {
    const auto message = [](const std::string& body) {
        const auto result = translates("f: (copy a: int, xs...: int) = {\n    " + body + "\n}\n");
        REQUIRE_FALSE(result.diagnostics.empty());
        return result.diagnostics.front().message;
    };
    CHECK(message("g := :() -> int = (xs$ * ... * 1);").ends_with("write '(... * xs$) * 1'"));
    CHECK(message("g := :() = { b := move a$; _ = b; };") ==
          "'move' marks a call argument, as 'f(move a$)' - elsewhere, write '(move a$)'");
}

TEST_CASE("arithmetic on an address is pointer arithmetic", "[validation][pointers]") {
    const auto in_body = [](const std::string& statement) {
        return translates("f: (copy a: int, p: *int) = {\n    " + statement + "\n}\n");
    };
    for (const auto* statement : {"x := a& + 1;", "x := a& - 1;", "x := 1 + a&;", "x := (a&) + 1;",
                                  "x := a&[1];", "x := (a&)[1];", "x := a&++;", "x := a& - p;",
                                  "x := \"(a& + 1)$\";"}) {
        INFO(statement);
        CHECK(has_diagnostic(in_body(statement), "pointer-arithmetic"));
    }
    for (const auto* statement : {"x := a&;", "x := a& == p;", "x := (a&)*;", "x := a & 1;"}) {
        INFO(statement);
        CHECK_FALSE(in_body(statement).has_errors());
    }
}

TEST_CASE("a capture or a dereference keeps the pointer-ness of its operand",
          "[validation][pointers][hunt]") {
    const auto in_member = [](const std::string& statement) {
        return checked("g: int = 0;\nH: type = { public p: *int = g&; }\n"
                          "S: @copyable type = {\n    public p: *int = g&;\n"
                          "    f: (this, px: *H) = {\n        " + statement + "\n    }\n}\n");
    };
    for (const auto* statement : {"l := :() = { q := this$.p + 1; _ = q; };",
                                  "l := :() -> *int = (p)$ + 1;", "q := px*.p + 1;"}) {
        INFO(statement);
        CHECK(has_diagnostic(in_member(statement), "pointer-arithmetic"));
    }
    for (const auto* statement : {"q := px*.p;", "l := :() -> *int = (p)$;"}) {
        INFO(statement);
        CHECK_FALSE(in_member(statement).has_errors());
    }
}

TEST_CASE("a fundamental type is not an operand", "[validation][types]") {
    const auto in_body = [](const std::string& statement) {
        return translates("f: (v) = {\n    " + statement + "\n}\n");
    };
    CHECK(has_diagnostic(in_body("x := v is int | double;"), "type-after-is"));
    CHECK(has_diagnostic(in_body("x := v is std::string | i32;"), "type-after-is"));
    CHECK(has_diagnostic(in_body("x := 1 + double;"), "type-as-operand"));
    CHECK(has_diagnostic(in_body("x := -int;"), "type-as-operand"));
    // A whole value, an assigned value and an index.
    for (const auto* statement : {"x := int;", "x: double = double;", "_ = int;", "v = bool;",
                                  "return int;", "_ = v[int];"}) {
        INFO(statement);
        CHECK(has_diagnostic(in_body(statement), "type-as-operand"));
    }
    CHECK(translates("f: () = {\n    y := 1.5;\n    x := (int) y;\n}\n").diagnostics.front().message ==
          "'(int)' is a C-style cast, which is not supported in Cpp2 - use 'expr as int' instead, "
          "which allows only type-safe conversions; to opt into possibly-lossy narrowing "
          "conversions, use 'unchecked_narrow<int>(expr)'");
    // A call's argument may be a function type's parameter.
    for (const auto* statement : {"x := v is int || v is double;", "x := int(3) + 1;",
                                  "x := sizeof(int) + 1;", "x := std::is_void_v<* i32> && true;",
                                  "x := :std::vector<int>=(1);",
                                  "x: std::function<int(bool)> = :(b: bool) -> int = b;",
                                  "x := std::is_same_v<int(bool), int>;"}) {
        INFO(statement);
        CHECK_FALSE(in_body(statement).has_errors());
    }
}

TEST_CASE("a type subject of is is not tested against a value", "[validation][types]") {
    const auto code = std::string{"type-subject-value"};
    const auto source = [](const std::string& body) {
        return translates("B: type = { }\nf: <T> (x: T) -> bool = " + body + ";\n");
    };
    for (const auto* body : {"T is 0", "int is (0)", "B is (:(v) = true)",
                             "inspect T -> bool { is int = true; is (1) = false; is _ = true; }"}) {
        INFO(body);
        CHECK(has_diagnostic(source(body), code));
    }
    for (const auto* body : {"x is 0", "T is int", "B is B", "(x) is (0)",
                             "inspect x -> bool { is 1 = true; is _ = false; }"}) {
        INFO(body);
        CHECK_FALSE(source(body).has_errors());
    }
}

TEST_CASE("a name after is that names a value is reported", "[validation][types][hunt]") {
    const auto code = std::string{"value-after-is"};
    const auto source = [](const std::string& body) {
        return translates("color: @enum type = { red; green; }\nk: int == 3;\n"
                          "N: namespace = { m: int == 4; T: type == int; }\n"
                          "p: (x: int) -> bool = x > 0;\n"
                          "f: <V: int, U: type> (x: int, c: color) -> bool = " + body + ";\n");
    };
    for (const auto* body : {"c is color::red", "x is k", "x is N::m", "x is p", "x is V",
                             "x is x", "inspect c -> bool { is color::green = true; is _ = false; }"}) {
        INFO(body);
        CHECK(has_diagnostic(source(body), code));
    }
    for (const auto* body : {"c is (color::red)", "x is (k)", "x is N::T", "x is U", "x is int",
                             "x is std::string", "x is (p)",
                             "inspect c -> bool { is (color::green) = true; is _ = false; }"}) {
        INFO(body);
        CHECK_FALSE(source(body).has_errors());
    }
    CHECK(rejects_once("main: () = {\n    y := 2;\n    _ = 1 is y;\n}\n", code, 3, 14));
}

TEST_CASE("a name after is that names a value of a Cpp1 line is reported",
          "[validation][types][mixed][hunt]") {
    const auto code = std::string{"value-after-is"};
    const auto source = [](const std::string& body) {
        return translates("enum E { e1 = 5 };\nconstexpr int cv = 5;\nint cf(int);\n"
                          "namespace ns { int nv = 1; }\nusing CT = int;\nstruct CS { };\n"
                          "f: (x: int) -> bool = " + body + ";\n");
    };
    for (const auto* body : {"x is e1", "x is cv", "x is cf", "x is ns::nv",
                             "inspect x -> bool { is cv = true; is _ = false; }"}) {
        INFO(body);
        CHECK(has_diagnostic(source(body), code));
    }
    for (const auto* body : {"x is (cv)", "x is (e1)", "x is CT", "x is CS", "x is E"}) {
        INFO(body);
        CHECK_FALSE(source(body).has_errors());
    }
}

TEST_CASE("the type marker alone after is or as is reported", "[validation][types][hunt]") {
    const auto code = std::string{"bare-type-marker"};
    const auto source = [](const std::string& body) {
        return translates("f: <T> (x: T) -> bool = " + body + ";\n");
    };
    for (const auto* body : {"x is type", "(x as type) == x",
                             "inspect x -> bool { is type = true; is _ = false; }"}) {
        INFO(body);
        CHECK(has_diagnostic(source(body), code));
    }
    for (const auto* body : {"x is type T::value_type", "x is T",
                             "(x as type T::value_type) == x"}) {
        INFO(body);
        CHECK_FALSE(has_diagnostic(source(body), code));
    }
    CHECK(rejects_once("main: () = {\n    x := 1;\n    _ = x is type;\n}\n", code, 3, 14));
    // A Cpp1 type named `type` is a type.
    CHECK_FALSE(translates("struct type { };\nf: (x: ::type) -> bool = x is type;\n")
                    .has_errors());
}

TEST_CASE("a ':=' after a declared type is reported at it", "[validation][recovery][hunt]") {
    CHECK(rejects_once("main: () = {\n    x: int := 1;\n}\n", "unexpected-type-token", 2, 12));
    CHECK(rejects_once("main: () = {\n    x: std::string := \"a\";\n}\n",
                       "unexpected-type-token", 2, 20));
    CHECK(rejects_once("x: int := 1;\n", "unexpected-type-token", 1, 8));
    CHECK(rejects_once("t: type = {\n    x: int := 1;\n}\n", "unexpected-type-token", 2, 12));
    CHECK(rejects_once("f: (x: int := 1) = { }\n", "unexpected-type-token", 1, 12));
}

TEST_CASE("an incomplete function expression is reported at it, in every expression",
          "[validation][recovery][hunt]") {
    const auto body = [](std::string_view statement) {
        return "main: () = {\n    " + std::string{statement} + "\n}\n";
    };
    CHECK(rejects_once(body("f := :(x);"), "function-expression-body", 2, 10));
    CHECK(rejects_once(body("f := :(x) -> int;"), "function-expression-body", 2, 10));
    CHECK(rejects_once(body("x := (:(a) -> int);"), "function-expression-body", 2, 11));
    CHECK(rejects_once(body("return :(a);"), "function-expression-body", 2, 12));
    CHECK(rejects_once(body("g := :(a) = :(b);"), "function-expression-body", 2, 17));
    CHECK(rejects_once(body("(x := :(a)) { }"), "function-expression-body", 2, 11));
    CHECK(rejects_once(body("f := :<T (x: T) = x;"), "unterminated-template-parameters", 2, 11));
    CHECK(rejects_once("f: () -> int = :(a);\n", "function-expression-body", 1, 16));
}

TEST_CASE("a statement keyword after an operand begins the next statement of one missing its ';'",
          "[validation][recovery][hunt]") {
    const auto body = [](std::string_view statements) {
        return "main: () = {\n    x := 1\n    " + std::string{statements} + "\n}\n";
    };
    CHECK(rejects_once(body("if x > 0 { }"), "missing-semicolon", 2, 10));
    CHECK(rejects_once(body("return;"), "missing-semicolon", 2, 10));
    CHECK(rejects_once(body("while x < 3 { x++; }"), "missing-semicolon", 2, 10));
    CHECK(rejects_once(body("for (1, 2) do (i) { _ = i; }"), "missing-semicolon", 2, 10));
    CHECK(rejects_once("main: () = {\n    for (1, 2) do (i) {\n        _ = i\n        break;\n"
                       "    }\n}\n", "missing-semicolon", 3, 13));
    CHECK(rejects_once("main: () = {\n    f := :() = { }\n    if true { }\n}\n",
                       "missing-semicolon", 2, 18));
    CHECK(rejects_once("f: () -> int = return 1;\n", "expression-body-return", 1, 16));
    CHECK(rejects_once("main: () = {\n    f := :() -> int = return 1;\n}\n",
                       "expression-body-return", 2, 23));
}

TEST_CASE("a value type's generated default constructor names itself when it cannot initialize "
          "a member, at the member", "[validation][recovery][hunt]") {
    const auto result = translates("t: @value type = {\n    operator=: (out this, v: int) = { x = v; }\n"
                                   "    x: int;\n}\n");
    REQUIRE(result.diagnostics.size() == 1);
    CHECK(result.diagnostics.front().message ==
          "a value type's generated default constructor cannot initialize 'x' - give it a "
          "default initializer, or write a default constructor 'operator=: (out this)'");
    CHECK(result.diagnostics.front().span.begin.line == 3);
    CHECK(result.diagnostics.front().span.begin.column == 5);
    CHECK_FALSE(translates("t: @value type = {\n    operator=: (out this, v: int) = { x = v; }\n"
                           "    x: int = 0;\n}\n").has_errors());
}

TEST_CASE("a metafunction that cannot apply is reported at its name, with the one it misspells",
          "[validation][hunt]") {
    CHECK(rejects_once("X: @interface @valu type = { }\n", "unsupported-metaclass", 1, 15));
    CHECK(translates("X: @valu type = { }\n").diagnostics.front().message ==
          "'@valu' is not supported - did you mean '@value'?");
    CHECK(translates("X: @frobnicate type = { }\n").diagnostics.front().message ==
          "'@frobnicate' is not supported");
    CHECK(rejects_once("X: @value @value type = { x: int = 0; }\n", "metafunction-repeated", 1, 11));
    CHECK(rejects_once("f: @value () = { }\n", "metafunction-requires-type", 1, 4));
}

TEST_CASE("a Cpp1 destructor name in a type names the Cpp2 destructor", "[validation][hunt]") {
    CHECK(rejects_once("X: type = {\n    ~X: () = { }\n}\n", "invalid-member-start", 2, 5));
    CHECK(translates("X: type = {\n    ~X: () = { }\n}\n").diagnostics.front().message ==
          "a destructor is written 'operator=: (move this) = { ... }'");
}

TEST_CASE("after a brace without its match only the unmatched braces and the first error are "
          "reported", "[validation][recovery][hunt]") {
    const auto reported = [](const std::string& source) {
        auto out = std::vector<std::string>{};
        for (const auto& issue : translates(source).diagnostics) {
            out.push_back(std::to_string(issue.span.begin.line) + ":" +
                          std::to_string(issue.span.begin.column) + " " + issue.code);
        }
        return out;
    };
    using list = std::vector<std::string>;
    CHECK(reported("main: () = {\n    x := 1;\n    }\n    y := 2;\n    z := 3;\n}\n") ==
          list{"4:5 namespace-scope-object-requires-type", "6:1 unmatched-close-brace"});
    CHECK(reported("t: type = {\n    f: (this) = { }\n    }\n    g: (this) = { }\n"
                   "    h: (this) = { }\n}\n") ==
          list{"4:9 this-parameter-scope", "6:1 unmatched-close-brace"});
    CHECK(reported("t: type = {\n    f: (this) = {\n        x := 1;\n    g: (this) = { }\n"
                   "    h: (this) = { }\n}\nmain: () = { }\n") ==
          list{"1:11 unterminated-block"});
    // A member whose `{` is missing reports its first statement.
    CHECK(reported("t: type = {\n    f: (this) =\n        x := 1;\n        y := 2;\n    }\n}\n") ==
          list{"3:11 incomplete-expression", "6:1 unmatched-close-brace"});
    // Only the first error is reported with the unmatched brace.
    CHECK(reported("a: int = 1 +;\nmain: () = {\n    x: int;\n    f(x);\n}\n}\n") ==
          list{"1:12 incomplete-expression", "6:1 unmatched-close-brace"});
    // A requires expression's `{` left open is the unmatched brace.
    CHECK(reported("c: <T> concept = requires (c: T, inout m: T) {\n    c.begin();\n"
                   "    m.clear();\nmain: () = {\n    x := 1;\n}\n") ==
          list{"1:46 unmatched-open-brace"});
    CHECK(reported("f: <T> (x: T) -> bool = requires (x: T {\n    x + x;\n};\n") ==
          list{"1:34 unmatched-open-parenthesis"});
}

TEST_CASE("a function without a body that has contracts reports only its missing body",
          "[validation][recovery][hunt]") {
    CHECK(rejects_once("f: (x: int) -> int pre(x > 0);\n", "missing-function-body", 1, 1));
}

TEST_CASE("a run of statements in a type or namespace body is reported at its first",
          "[validation][recovery][hunt]") {
    const auto reported = [](const std::string& source) {
        auto out = std::vector<std::string>{};
        for (const auto& issue : translates(source).diagnostics) {
            out.push_back(std::to_string(issue.span.begin.line) + " " + issue.code);
        }
        return out;
    };
    using list = std::vector<std::string>;
    CHECK(reported("t: type = {\n    x: int = 0;\n    f(x);\n    x = 2;\n    if x { }\n"
                   "    return x;\n    std::cout << x;\n    ++x;\n    y: int = 1;\n"
                   "    for v do (e) { }\n}\nN: namespace = {\n    f(1);\n    g(2);\n}\n"
                   "K: namespace = {\n    ::N::f(1);\n}\nL: namespace = {\n    p* = 1;\n"
                   "    N::p* = 1;\n}\n") ==
          list{"3 statement-scope", "8 cpp1-prefix-increment", "10 statement-scope", "13 statement-scope",
               "17 statement-scope", "20 statement-scope"});
    // `static_assert` begins a statement, and after one so does `name = value`.
    CHECK(reported("t: type = {\n    static_assert(true);\n    x = 1;\n    static_assert(1 > 0);\n"
                   "    y: int = 0;\n    y = 2;\n}\n") ==
          list{"2 statement-scope", "6 missing-declaration-separator"});
    CHECK(translates("t: type = {\n    f(1);\n}\n").diagnostics.front().message ==
          "a statement must be inside a function body - a type body holds only declarations");
    // A name that a declaration's ':' does not follow is still reported as such.
    CHECK(rejects_once("t: type = {\n    a b;\n}\n", "missing-declaration-separator", 2, 5));
}

TEST_CASE("an alias or an object without an initializer reports its missing ';' at the end of "
          "its scope", "[validation][recovery][hunt]") {
    CHECK(rejects_once("t: type = {\n    u: type == int\n}\n", "missing-semicolon", 2, 16));
    CHECK(rejects_once("u: type == int\nmain: () = { x: u = 1; }\n", "missing-semicolon", 1, 12));
    CHECK(rejects_once("u: type == int\n", "missing-semicolon", 1, 12));
    CHECK(rejects_once("t: type = {\n    a: int = 1;\n    b: int\n}\n", "missing-semicolon", 3, 8));
    CHECK(rejects_once("t: @union type = {\n    a: int;\n    b: std::string\n}\n",
                       "missing-semicolon", 3, 8));
    CHECK(rejects_once("t: type = {\n    u: type == int;;\n}\n", "empty-declaration", 2, 20));
    CHECK_FALSE(translates("t: type = {\n    u: type == int;\n    v: int == 2;\n"
                           "    w: type == std::vector<u>;\n}\nn: namespace == std;\n"
                           "w: type == std::array<int, (3 > 2)>;\n").has_errors());
}

TEST_CASE("a declared type ends before the end of the file", "[validation][recovery][hunt]") {
    const auto message = [](const std::string& source) {
        const auto result = translates(source);
        return result.diagnostics.size() == 1 ? result.diagnostics.front().message : "";
    };
    CHECK(message("x: int*\n") == "'int*' is a Cpp1 declarator; write the Cpp2 type '*int'");
    CHECK(message("x: int const\n") ==
          "'int const' is a Cpp1 declarator; write the Cpp2 type 'const int'");
    CHECK(rejects_once("x: int\n", "uninitialized-namespace-object", 1, 1));
}

TEST_CASE("a Cpp1 '{' left open at the end of the file is reported at it",
          "[validation][recovery][hunt]") {
    CHECK(rejects_once("#include <iostream>\nint g() {\n    return 2;\nmain: () = {\n"
                       "    std::cout << g();\n}\n", "unterminated-block", 2, 9));
    CHECK_FALSE(translates("#if 1\nnamespace N {\n#else\nnamespace M {\n#endif\nint g();\n}\n"
                           "main: () = { }\n").has_errors());
}

TEST_CASE("a contract condition without parentheses is reported at it",
          "[validation][recovery][hunt]") {
    CHECK(rejects_once("f: (x: int) pre x > 0 = { }\n", "unparenthesized-contract", 1, 17));
    CHECK(rejects_once("f: (x: int) -> int post r > 0 = x;\n", "unparenthesized-contract", 1, 25));
    CHECK(rejects_once("main: () = {\n    x := 1;\n    assert x > 0;\n    y := 2;\n}\n",
                       "unparenthesized-contract", 3, 12));
    CHECK(rejects_once("main: () = {\n    x := true;\n    assert !x;\n}\n",
                       "unparenthesized-contract", 3, 12));
    CHECK_FALSE(translates("main: () = {\n    assert := 3;\n    pre := 1;\n    post := pre + 1;\n"
                           "    std::cout << assert + post;\n}\n").has_errors());
}

TEST_CASE("a contract after the '=' or '==' of a function body is reported at it",
          "[validation][recovery][hunt]") {
    CHECK(rejects_once("f: (x: int) -> int == pre(x > 0) = x * 2;\n", "contract-after-body", 1, 23));
    CHECK(rejects_once("f: (x: int) -> int = post<cpp2::testing>(true) = { return x; }\n",
                       "contract-after-body", 1, 22));
    CHECK(rejects_once("S: type = { g: (this, x: int) -> int == pre(x > 0) = x; }\n",
                       "contract-after-body", 1, 41));
    CHECK(rejects_once("main: () = { f := :(x: int) -> int = pre(x > 0) = x; }\n",
                       "contract-after-body", 1, 38));
    CHECK_FALSE(translates("pre: (x: int) -> int = x;\nf: (x: int) -> int = pre(x);\n"
                           "g: (x: int) -> bool = pre(x) == 1;\n").has_errors());
}

TEST_CASE("a signature part after a requires clause is reported as out of order",
          "[validation][recovery][hunt]") {
    CHECK(rejects_once("f: <T> (x: T) requires std::integral<T> -> T = x;\n",
                       "contract-after-requires", 1, 41));
    CHECK(rejects_once("f: <T> (x: T) requires std::integral<T> throws = { }\n",
                       "contract-after-requires", 1, 41));
    CHECK_FALSE(translates("g: <T> (x: T) -> T requires requires(t: T) { { t + 1 } -> "
                           "std::same_as<T>; } = x;\nmain: () = { _ = g(1); }\n").has_errors());
}

TEST_CASE("an inspect alternative that does not parse is reported in it",
          "[validation][recovery][hunt]") {
    const auto inspect = [](std::string_view alternative) {
        return "main: () = {\n    x := 1;\n    r := inspect x -> int {\n        " +
            std::string{alternative} + "\n        is _ = 20;\n    };\n}\n";
    };
    CHECK(rejects_once(inspect("is 1 => 10;"), "incomplete-expression", 4, 15));
    CHECK(rejects_once(inspect("1 = 10;"), "invalid-inspect", 4, 9));
    CHECK(rejects_once(inspect("is 1: 10;"), "invalid-inspect", 4, 9));
    CHECK(rejects_once("main: () = {\n    x := 1;\n    std::cout << (inspect x -> int "
                       "{ is 1 = 10 +; is _ = 20; });\n}\n", "incomplete-expression", 3, 48));
}

TEST_CASE("a word or type between ':' and a function's parameters is reported",
          "[validation][recovery][hunt]") {
    CHECK(rejects_once("t: type = { f: override (this) -> int = 9; }\n", "signature-order", 1, 16));
    CHECK(rejects_once("g: int (x: int) = x;\n", "signature-order", 1, 4));
    CHECK(rejects_once("g: inline (x: int) -> int = x;\n", "signature-order", 1, 4));
    CHECK_FALSE(translates("g: (x: int) -> int = x;\np: *(x: int) -> int = g&;\n"
                           "h: <T> (x: T) -> T = x;\n").has_errors());
}

TEST_CASE("a misplaced 'throws' or contract is reported at it", "[validation][recovery][hunt]") {
    CHECK(rejects_once("f: (x: int) -> int throws = x;\n", "signature-order", 1, 20));
    CHECK(rejects_once("f: (x: int) -> std::vector<int> throws;\n", "signature-order", 1, 33));
    CHECK(rejects_once("x: int throws = 1;\n", "signature-on-object", 1, 8));
    CHECK(rejects_once("x: int pre(true) = 1;\n", "signature-on-object", 1, 8));
    CHECK(rejects_once("t: type = { x: int pre(true) = 1; }\n", "signature-on-object", 1, 20));
    CHECK(rejects_once("main: () = {\n    x: int throws = 1;\n}\n", "signature-on-object", 2, 12));
    CHECK_FALSE(translates("throws: type = { }\nh: (t: throws) -> throws = t;\n").has_errors());
}

TEST_CASE("a contract before a function's parameters, or on a type, is reported at it",
          "[validation][contracts][hunt]") {
    CHECK(rejects_once("f: <T> pre(true) (x: T) = { }\n", "signature-order", 1, 8));
    CHECK(rejects_once("t: type pre(true) = { }\n", "signature-on-object", 1, 9));
    CHECK(rejects_once("t: @value type post(true) = { }\n", "signature-on-object", 1, 16));
    CHECK(rejects_once("t: type pre<audit>(true) = { }\n", "signature-on-object", 1, 9));
    const auto grouped = translates("f: <T> pre<audit>(true) (x: T) = { }\n");
    CHECK(std::any_of(grouped.diagnostics.begin(), grouped.diagnostics.end(), [](const auto& value) {
        return value.code == "signature-order" && value.message.starts_with("'pre' is out of order");
    }));
    const auto bare = translates("f: pre(true) (x: int) = { }\n");
    CHECK(std::any_of(bare.diagnostics.begin(), bare.diagnostics.end(), [](const auto& value) {
        return value.message.starts_with("'pre' is out of order");
    }));
}

TEST_CASE("an enumerator without its ';' is reported as missing it",
          "[validation][recovery][hunt]") {
    CHECK(rejects_once("t: @flag_enum<int> type = {\n    a;\n    b\n}\n", "missing-semicolon", 3, 5));
    CHECK(rejects_once("t: @enum type = {\n    a\n    b;\n}\n", "missing-semicolon", 2, 5));
    CHECK(rejects_once("t: type = {\n    a\n    b;\n}\n", "missing-declaration-separator", 2, 5));
}

TEST_CASE("an expression body that runs into Cpp1 code is reported once",
          "[validation][recovery][hunt]") {
    CHECK(rejects_once("f: () -> int = 1\nint g() { return 2; }\nh: int = 1;\n",
                       "juxtaposed-operands", 2, 1));
    CHECK(rejects_once("f: () -> int = 1\ng: () -> int = { return 2; }\n",
                       "missing-semicolon", 1, 16));
}

TEST_CASE("a '}' without its '{' between Cpp2 declarations is reported as unmatched",
          "[validation][recovery][hunt]") {
    CHECK(rejects_once("f: () -> int = { return 1; } }\nmain: () = { }\n",
                       "unmatched-close-brace", 1, 30));
}

TEST_CASE("a named jump to no loop is reported, not the loop's unused name",
          "[validation][recovery][hunt]") {
    CHECK(rejects_once("main: () = {\n    outer: for (1, 2) do (x) {\n        break inner;\n"
                       "    }\n}\n", "unknown-loop-label", 3, 9));
    CHECK(rejects_once("main: () = {\n    a: while true { b: while true { break a; } }\n}\n",
                       "unused-loop-label", 2, 21));
}

TEST_CASE("an error inside a named loop is not also reported as the loop's unused name",
          "[validation][recovery][hunt]") {
    CHECK(rejects_once("main: () = {\n    outer: for (1, 2) do (x) {\n        inspect x {\n"
                       "            is 2 = { break outer; }\n            is _ = { }\n"
                       "        }\n    }\n}\n", "invalid-inspect", 3, 9));
    CHECK(has_diagnostic(
        translates("main: () = {\n    a: while true { }\n    inspect 1 { is _ = { } }\n}\n"),
        "unused-loop-label"));
}

TEST_CASE("a statement that does not parse is not also reported as missing its ';'",
          "[validation][recovery][hunt]") {
    CHECK(rejects_once("main: () = {\n    x := 1;\n    elif x == 2 { }\n}\n",
                       "invalid-statement-expression", 3, 5));
    CHECK(rejects_once("main: () = {\n    x := 1;\n    x = 2\n}\n", "missing-semicolon", 3, 9));
}

TEST_CASE("a member's '(' without its ')' is reported at the '(', not as the type's '{'",
          "[validation][recovery][hunt]") {
    CHECK(rejects_once("S: type = {\n    f: (this, s: std::string -> int = 2;\n"
                       "    g: (this) -> int = 1;\n}\nmain: () = { }\n",
                       "unterminated-parameters", 2, 8));
    CHECK(rejects_once("N: namespace = {\n    v: std::vector<int> = (1, 2;\n    w: int = 3;\n}\n",
                       "unmatched-open-parenthesis", 2, 27));
}

TEST_CASE("a function expression body with a '(' left open ends at its ';'",
          "[validation][recovery][hunt]") {
    CHECK(rejects_once("main: () = {\n    v := 1;\n    g := :() = v.size(1;\n    h := 2;\n}\n",
                       "unmatched-open-parenthesis", 3, 22));
}

TEST_CASE("an inspect pattern that begins with 'is' is reported there",
          "[validation][recovery][inspect][hunt]") {
    for (const auto* alternatives : {"is 1 = 10; is is _ = 0;", "is is 1 = 10; is _ = 0;"}) {
        INFO(alternatives);
        const auto source = std::string{"main: () = {\n    n := 2;\n    x := inspect n -> int {\n"
                                        "        "} + alternatives + "\n    };\n}\n";
        const auto column = std::string_view{alternatives}.find("is is") + 12;
        CHECK(rejects_once(source, "invalid-inspect", 4, static_cast<std::uint32_t>(column)));
    }
}

TEST_CASE("an inspect pattern that does not parse is reported where it stops",
          "[validation][recovery][inspect][hunt]") {
    const auto inspect = [](std::string_view prefix, std::string_view alternative) {
        return "main: () = {\n    n := 2;\n    " + std::string{prefix} + "inspect n -> int {\n"
            "        " + std::string{alternative} + "\n        is _ = 0;\n    };\n}\n";
    };
    CHECK(rejects_once(inspect("x := ", "is 1 + 1 = 10;"), "invalid-inspect", 4, 14));
    CHECK(rejects_once(inspect("x := ", "is int is int = 10;"), "invalid-inspect", 4, 16));
    CHECK(rejects_once(inspect("x := ", "is n.size = 10;"), "invalid-inspect", 4, 13));
    CHECK(rejects_once(inspect("x := ", "is int* = 10;"), "invalid-inspect", 4, 12));
    CHECK(rejects_once(inspect("std::cout << ", "is 1 + 1 = 10;"), "invalid-inspect", 4, 14));
    CHECK(rejects_once(inspect("x := 1 + ", "is (1 +) = 10;"), "incomplete-expression", 4, 15));
}

TEST_CASE("a repeated ':' or '=' is reported once, at the second",
          "[validation][recovery][hunt]") {
    CHECK(rejects_once("f: : () = { }\nmain: () = { }\n", "repeated-token", 1, 4));
    CHECK(rejects_once("x: : int = 10;\nmain: () = { }\n", "repeated-token", 1, 4));
    CHECK(rejects_once("S: type = {\n    operator=: : (out this, s: int) = { }\n"
                       "    area: (this) -> int = 1;\n}\n", "repeated-token", 2, 16));
    CHECK(rejects_once("main: () = {\n    x: : int = 1;\n    std::cout << x;\n}\n",
                       "repeated-token", 2, 8));
    CHECK(rejects_once("Cell: type = = {\n    public v: int = 1;\n}\n", "repeated-token", 1, 14));
    CHECK(rejects_once("f: () = = { }\nmain: () = { }\n", "repeated-token", 1, 9));
    CHECK(rejects_once("N: namespace = = { }\n", "repeated-token", 1, 16));
    CHECK(rejects_once("main: () = {\n    f := :() -> int = = {\n        return 1;\n    };\n}\n",
                       "repeated-token", 2, 23));
    CHECK(rejects_once("x: int = = 1;\n", "repeated-token", 1, 10));
}

TEST_CASE("a '::' without a name after it is reported at the '::'",
          "[validation][recovery][hunt]") {
    CHECK(rejects_once("main: () = {\n    std:: << 1;\n}\n", "incomplete-expression", 2, 8));
    CHECK(rejects_once("main: () = {\n    std::;\n}\n", "incomplete-expression", 2, 8));
    CHECK(rejects_once("main: () = {\n    x;\n}\n", "unused-expression-statement", 2, 5));
}

TEST_CASE("a statement before a declaration is reported as missing its ';'",
          "[validation][recovery][hunt]") {
    CHECK(rejects_once("main: () = {\n    a::print()\n    x := 1;\n}\n", "missing-semicolon", 2, 14));
    CHECK(rejects_once("f: (n: int) = { }\nmain: () = {\n    f(1)\n    y: int = 1;\n}\n",
                       "missing-semicolon", 3, 8));
}

TEST_CASE("a token that cannot begin a declaration's type is reported after its ':'",
          "[validation][recovery][hunt]") {
    CHECK(rejects_once("main: ) = {\n    x := 1;\n}\n", "unexpected-type-token", 1, 7));
    CHECK(rejects_once("T: catch = {\n    x: int = 1;\n}\nmain: () = { }\n",
                       "keyword-type", 1, 4));
    CHECK(rejects_once("S: type = {\n    f: ) = { }\n}\n", "unexpected-type-token", 2, 8));
    CHECK(rejects_once("main: () = {\n    f: catch = 1;\n}\n", "keyword-type", 2, 8));
    CHECK(translates("f: (x: , inout _:) = { }\nmain: () = { }\n").diagnostics.empty());
}

TEST_CASE("a file-scope declaration with a stray token is skipped through its body",
          "[validation][recovery][hunt]") {
    CHECK(rejects_once("main: final) = {\n    x := 1;\n}\n", "unexpected-token", 1, 12));
    CHECK(rejects_once("x: int, y: int = 1;\n", "top-level-comma", 1, 7));
}

TEST_CASE("a declared type with a bracket left open is reported there and ends at its ';'",
          "[validation][recovery][hunt]") {
    CHECK(rejects_once("S: type = {\n    count: decltype(f() = 5;\n    g: int = 1;\n}\n",
                       "unmatched-open-parenthesis", 2, 20));
    CHECK(rejects_once("S: type = {\n    call: *(x: int -> int;\n    g: int = 1;\n}\n",
                       "unmatched-open-parenthesis", 2, 12));
    CHECK(rejects_once("S: type = {\n    b: *(x: int) -> -> void;\n    g: int = 1;\n}\n",
                       "unexpected-type-token", 2, 21));
}

TEST_CASE("a value with a '{' left open ends at the ';' after the blocks it holds",
          "[validation][recovery][hunt]") {
    const auto result =
        translates("sized: <T> (x: T) -> bool = requires { { x.size(); };\nmain: () = { }\n");
    CHECK(result.diagnostics.size() == 1);
}

TEST_CASE("a '$' in a broken postcondition or function expression yields to its error",
          "[validation][recovery][hunt]") {
    CHECK(rejects_once("check: (inout s: std::string) post(s.size(while == s.size()$ + 1) = "
                       "{ s += \"!\"; }\nmain: () = { }\n",
                       "unmatched-open-parenthesis", 1, 35));
    CHECK(rejects_once("main: () = {\n    y := 2;\n    f continue :() = y$ * 10;\n}\n",
                       "unused-expression-statement", 3, 5));
    const auto body = translates("main: () = {\n    s := 1;\n    f(:)( = { _ = s$; });\n}\n");
    REQUIRE(body.diagnostics.size() == 1);
    CHECK(body.diagnostics.front().code != "unsupported-capture");
}

TEST_CASE("a declaration a syntax error may have dropped hides the flow analyses' errors",
          "[validation][recovery][hunt]") {
    const auto with = [](std::string_view experiment, const std::string& source) {
        auto options = cppfrontier::translation_options{};
        REQUIRE(options.experiments.enable(experiment));
        return cppfrontier::translator{}.translate_source(source, options);
    };
    // A member that does not parse is skipped, and its type kept.
    const auto delegate = with("delegate",
        "Counter: type = {\n    count: i32 = 0;\n    =: (out this) = { }\n"
        "    add: (inout this) = { count++; }\n}\n"
        "Service: @delegate<counter> type = {\n    counter: Counter = ();\n"
        "    operator=: (out this) = { }\n}\nmain: () = { }\n");
    REQUIRE(delegate.diagnostics.size() == 1);
    CHECK(delegate.diagnostics.front().code == "invalid-member-start");
    const auto linear = with("linear",
        "Handle: @linear type = {\n    public id: int;\n"
        "    operator=: (out this, id_: int) = { id = id_; }\n}\n"
        "close: (move h h: Handle) = { }\n"
        "main: () = {\n    c := Handle(1);\n    close(c);\n}\n");
    REQUIRE(linear.diagnostics.size() == 1);
    CHECK(linear.diagnostics.front().span.begin.line == 5);
}

TEST_CASE("a block after an expression is reported at the block, before the next statement",
          "[validation][recovery][hunt]") {
    CHECK(rejects_once("f: (n: int) = {\n    e := n;\n    e < 0 { return; }\n"
                       "    if n == 1 { return; }\n}\n", "braced-list", 3, 11));
    CHECK(rejects_once("f: (n: int) = {\n    move { std::cout << n; }\n"
                       "    for (1, 2) do (i) { }\n}\n", "braced-list", 2, 10));
    const auto block = translates("f: (n: int) = {\n    e := n;\n    e < 0 { return; }\n}\n");
    REQUIRE(block.diagnostics.size() == 1);
    CHECK(block.diagnostics.front().message.starts_with("a block '{ ... }' cannot follow"));
}

TEST_CASE("a Cpp2 declaration ends at its body's '}' though a '(' is left open in it",
          "[validation][recovery][hunt]") {
    CHECK(rejects_once("main: () = {\n    x := f(1;\n}\n\n#define TWICE(x) ((x) * 2)\n",
                       "unmatched-open-parenthesis", 2, 11));
}

TEST_CASE("a return value with a bracket left open is reported at the bracket",
          "[validation][recovery][hunt]") {
    CHECK(rejects_once("f: (n: int) -> int = {\n    return n + (1 + n;\n}\n",
                       "unmatched-open-parenthesis", 2, 16));
    CHECK(rejects_once("f: (v: std::vector<int>) -> int = {\n    return v[0;\n}\n",
                       "unmatched-open-bracket", 2, 13));
}

TEST_CASE("a mixed 'is' and 'as' or a missing 'is _' is not reported after a dropped declaration",
          "[validation][recovery][hunt]") {
    CHECK(rejects_once("total: <> (xs: std::vector<int>) -> int = {\n    i := 0;\n"
                       "    while i < xs.ssize() && xs[i] is int as o next i++ { }\n"
                       "    return 0;\n}\n", "empty-template-parameter-list", 1, 8));
    auto options = cppfrontier::translation_options{};
    REQUIRE(options.experiments.enable("adt"));
    REQUIRE(options.experiments.enable("patterns"));
    const auto result = cppfrontier::translator{}.translate_source(
        "Tree: requiresadt type = {\n    Leaf: (v: int);\n    Node: (n: int);\n}\n"
        "sum: (t: Tree) -> int = inspect t -> int {\n    is Tree::Leaf(v) = v;\n"
        "    is Tree::Node(n) = n;\n};\n", options);
    REQUIRE(result.diagnostics.size() == 1);
    CHECK(result.diagnostics.front().span.begin.line == 1);
}

TEST_CASE("a missing 'is _' is not reported after a metafunction fails",
          "[validation][recovery][hunt]") {
    auto options = cppfrontier::translation_options{};
    REQUIRE(options.experiments.enable("adt"));
    REQUIRE(options.experiments.enable("patterns"));
    const auto result = cppfrontier::translator{}.translate_source(
        "Shape: @adt type = {\n    Circle: (r: double);\n    Circle: (r: double);\n"
        "    Rect: (w: double);\n}\n"
        "a: (s: Shape) -> int = inspect s -> int { is Shape::Circle = 1; is Shape::Rect = 2; };\n"
        "b: (s: Shape) -> int = inspect s -> int { is Shape::Rect = 2; };\n", options);
    REQUIRE(result.diagnostics.size() == 1);
    CHECK(result.diagnostics.front().code == "adt-duplicate-case");
}

TEST_CASE("a catch without a try is reported once for its handlers, and its block read on",
          "[validation][recovery][hunt]") {
    CHECK(rejects_once("main: () = {\n    catch (e: int) { }\n    catch (_) { }\n    x := 1;\n}\n",
                       "catch-without-try", 2, 5));
    const auto apart = translates("main: () = {\n    catch (_) { }\n    x := 1;\n    catch (_) { }\n}\n");
    CHECK(apart.diagnostics.size() == 2);
    CHECK(rejects_once("main: () = {\n    x := 1;\n    catch (e: int) { x = 2; }\n    y := x;\n}\n",
                       "catch-without-try", 3, 5));
    CHECK(rejects_once("main: () = {\n    catch (_) { }\n}\n", "catch-without-try", 2, 5));
}

TEST_CASE("an initializer or expression body with a '{' left open is reported at the brace",
          "[validation][recovery][hunt]") {
    CHECK(rejects_once("c: (t: int) -> int = inspect t -> int {\n    is 1 = 2;\n    is 2 = 3;\n"
                       "    is _ = 4;\n\nmain: () = {\n    x := 1;\n}\n",
                       "unmatched-open-brace", 1, 39));
    CHECK(rejects_once("v: std::vector<int> = {1, 2;\nmain: () = { }\n", "unmatched-open-brace", 1, 23));
}

TEST_CASE("a list that does not parse is reported at its fault, not at a ',' between items",
          "[validation][recovery][hunt]") {
    CHECK(rejects_once("main: () = {\n    v: std::vector<int> = (1, 2, x :int = 4, 5);\n}\n",
                       "incomplete-expression", 2, 36));
    CHECK(rejects_once("main: () = {\n    v := g(1,\n        2,\n        static_assert(3);\n"
                       "        4);\n}\n", "incomplete-expression", 4, 25));
    CHECK(rejects_once("main: () = {\n    v := g(1, , 2);\n}\n", "incomplete-expression", 2, 13));
}

TEST_CASE("a requires clause with a '(' left open is reported there, and the body still read",
          "[validation][recovery][hunt]") {
    CHECK(rejects_once("box: <T> type requires (T().size( == 0) = {\n    public v: T = ();\n}\n"
                       "main: () = { }\n", "unmatched-open-parenthesis", 1, 24));
}

TEST_CASE("a function expression without its ':' and a stray 'next' say what is missing",
          "[validation][recovery][hunt]") {
    const auto lambda = translates("main: () = {\n    x := 1;\n    f := () = x$;\n}\n");
    REQUIRE(lambda.diagnostics.size() == 1);
    CHECK(lambda.diagnostics.front().message.starts_with("a function expression begins with ':'"));
    const auto loop = translates("main: () = {\n    i := 0;\n    i < 4 next i++;\n}\n");
    REQUIRE(loop.diagnostics.size() == 1);
    CHECK(loop.diagnostics.front().message.starts_with("'next' follows the condition"));
}

TEST_CASE("a ':(' after a file-scope '}' begins a declaration without a name",
          "[validation][recovery][hunt]") {
    CHECK(rejects_once("f: () -> int = {\n    return 4;\n}: (x: int) -> int = {\n"
                       "    return 0;\n}\nmain: () = { }\n", "unexpected-token", 3, 2));
}

TEST_CASE("a statement keyword inside a '{ ... }' that does not parse is not the error",
          "[validation][recovery][hunt]") {
    const auto result = translates("d: (s: int) -> int = s -> int {\n    is 1 if s > 0 = 2;\n"
                                   "    is _ = 0;\n};\nmain: () = { }\n");
    REQUIRE(result.diagnostics.size() == 1);
    CHECK(result.diagnostics.front().span.begin.line == 1);
    CHECK(result.diagnostics.front().span.begin.column == 24);
}

TEST_CASE("a Cpp2 declaration ends at a '}' that closes no '{' of it",
          "[validation][recovery][hunt]") {
    CHECK(rejects_once("Speed: type = using }\n\nmain: () -> int = {\n    c := 7;\n    return c;\n}\n",
                       "incomplete-expression", 1, 15));
}

TEST_CASE("an inspect alternative keeps a literal's suffix", "[validation][inspect][hunt]") {
    CHECK(rejects_once("f: (s: std::string) -> int = inspect s -> int {\n"
                       "    is \"c\"s = \"x\"s +;\n    is _ = 0;\n};\n",
                       "incomplete-expression", 2, 20));
    CHECK_FALSE(translates("f: (s: std::string) -> int = inspect s -> int {\n"
                           "    is \"c\"s = 1;\n    is _ = 0;\n};\n")
                    .has_errors());
}

TEST_CASE("'is' and 'as' after a postfix '&' or '*' are operators of one chain",
          "[validation][hunt]") {
    CHECK(rejects_once("main: () = {\n    x := 3;\n    _ = x& is *int as bool;\n}\n",
                       "mixed-is-as", 3, 20));
    CHECK(rejects_once("main: () = {\n    x := 3;\n    _ = x&* is int as bool;\n}\n",
                       "mixed-is-as", 3, 20));
    CHECK(rejects_once("main: () = {\n    x := 3;\n    _ = x& as *_;\n}\n",
                       "deduced-type-operand", 3, 16));
}

TEST_CASE("adjacent literals are juxtaposed unless both are strings",
          "[validation][expressions][juxtaposition][hunt]") {
    for (const auto* source : {"f: () = { x := 'a'\"b\"; }\n", "f: () = { x := 1\"b\"; }\n",
                               "f: () = { x := \"a\"'b'; }\n", "f: () = { x := 'a'1; }\n"}) {
        CAPTURE(source);
        CHECK(translates(source).has_errors());
    }
    CHECK_FALSE(translates("f: () = { using std::literals::_; x := \"a\"s\"b\"; }\n").has_errors());
}

TEST_CASE("a postfix operator after the type of 'is' or 'as' asks for parentheses",
          "[validation][expressions][hunt]") {
    CHECK(rejects_once("f: (x: int) -> long = x as long.f();\n", "postfix-after-is-as", 1, 32));
    CHECK(rejects_once("f: (x: int) = { _ = x is int[0]; }\n", "postfix-after-is-as", 1, 29));
    CHECK(rejects_once("f: (x: int) = { _ = \"(x as long++)$\"; }\n", "postfix-after-is-as", 1, 32));
    const auto result = translates("f: (x: std::string) -> long = x as std::string_view.size();\n");
    REQUIRE(result.diagnostics.size() == 1);
    CHECK(result.diagnostics[0].message ==
          "'.' cannot follow the type after 'as' - to apply it to the result, parenthesize "
          "the 'as' expression, as in '(x as T).'");
}

TEST_CASE("a Cpp1 pointer declarator after the type of 'is' or 'as' names the Cpp2 spelling",
          "[validation][expressions][pointers][hunt]") {
    CHECK(rejects_once("f: (p: *int) = { _ = p as int*; }\n", "cpp1-declarator-after-is-as", 1,
                       30));
    CHECK(rejects_once("f: (p: *int) = { if p is int* { } }\n", "cpp1-declarator-after-is-as", 1,
                       29));
    CHECK(rejects_once("f: (p: **int) -> int = { q := p as int**; return 0; }\n",
                       "cpp1-declarator-after-is-as", 1, 39));
    const auto result = translates("S: type = { }\nf: (p: *S) = { _ = p as S*; }\n");
    REQUIRE(result.diagnostics.size() == 1);
    CHECK(result.diagnostics[0].message ==
          "'*' cannot follow the type after 'as' - a pointer type is written '*T', as in "
          "'x as *T'");
    // A `*` with an operand is a multiplication.
    CHECK_FALSE(translates("f: (x: long) -> int = x as int * 2;\n").has_errors());
}

TEST_CASE("an operand missing in a typed value's value is reported there", "[validation][recovery][hunt]") {
    CHECK(rejects_once("main: () = {\n    x := :std::vector<int> = (1, 2 +);\n}\n",
                       "incomplete-expression", 2, 36));
    CHECK(rejects_once("main: () = {\n    for :std::vector<int> = (1, std::) do (s) { }\n}\n",
                       "incomplete-expression", 2, 36));
    CHECK(rejects_once("main: () = {\n    x := 1 + :int = (2 +);\n}\n",
                       "incomplete-expression", 2, 24));
    CHECK(rejects_once("main: () = {\n    x := f(:int = 2 +, 3);\n}\n",
                       "incomplete-expression", 2, 21));
}

TEST_CASE("a missing ';' after a function expression is reported at its end",
          "[validation][recovery][hunt]") {
    CHECK(rejects_once("main: () = {\n    f := :(copy k: int) = {\n        k++;\n    }\n"
                       "    g := 1;\n}\n",
                       "missing-semicolon", 4, 5));
    // So an error inside its body, before that, is the one kept.
    const auto result = translates("main: () = {\n    f := :(copy k: int) = {\n"
                                   "        if k { k = k.}(k); }\n    };\n}\n");
    REQUIRE(!result.diagnostics.empty());
    CHECK(result.diagnostics.front().message == "'.' must be followed by a member name");
    CHECK(result.diagnostics.front().span.begin.line == 3);
}

TEST_CASE("a missing 'is _' is not reported after a syntax error in a member of an @adt",
          "[validation][recovery][hunt]") {
    auto options = cppfrontier::translation_options{};
    REQUIRE(options.experiments.enable("adt"));
    REQUIRE(options.experiments.enable("patterns"));
    const auto result = cppfrontier::translator{}.translate_source(
        "Shape: @adt type = {\n    Circle: (r: double);\n    Rect: w: double, h: double);\n}\n"
        "area: (s: Shape) -> int = inspect s -> int {\n    is Shape::Circle = 1;\n"
        "    is Shape::Rect = 2;\n};\n", options);
    for (const auto& issue : result.diagnostics) UNSCOPED_INFO(issue.message);
    REQUIRE(result.diagnostics.size() == 1);
    CHECK(result.diagnostics.front().span.begin.line == 3);
}

TEST_CASE("a directive after a ';' ends a Cpp2 declaration though a '(' is left open in it",
          "[validation][recovery][hunt]") {
    CHECK(rejects_once("f: (a: std::array<int, 3>( -> int = 0;\n#define NUMBER long\n"
                       "#define TWICE(x) ((x) * 2)\nmain: () = { }\n",
                       "unterminated-parameters", 1, 4));
}

TEST_CASE("a block after an expression is reported before the declarations in it",
          "[validation][recovery][hunt]") {
    CHECK(rejects_once("main: () = static_assert\n    {(1 == 1);\n    x: int == 3;\n}\n",
                       "braced-list", 2, 5));
    CHECK(rejects_once("main: () = {\n    x := 1;\n    x < 3 { y: int = 2; }\n}\n",
                       "braced-list", 3, 11));
}

TEST_CASE("a type left open does not report the function expressions it holds as unnamed members",
          "[validation][recovery][hunt]") {
    CHECK(rejects_once("f: std::function<int()> = :() -> int = 1;\n"
                       "reader: type = {\n    g: (this) -> int = f{);\n}\n",
                       "unterminated-block", 2, 16));
}

TEST_CASE("an error in a nested inspect is not also reported at the enclosing inspect",
          "[validation][recovery][inspect][hunt]") {
    CHECK(rejects_once("f: (x: int) -> int = inspect x -> int {\n"
                       "    is 1 = inspect x -> int { is 1 = 2 ); is _ = 3; };\n"
                       "    is _ = 3;\n};\n",
                       "invalid-inspect", 2, 38));
}

TEST_CASE("a malformed pattern is reported, not a type in an earlier pattern",
          "[validation][recovery][inspect][hunt]") {
    auto options = cppfrontier::translation_options{};
    REQUIRE(options.experiments.enable("patterns"));
    const auto result = cppfrontier::translator{}.translate_source(
        "kind: (x: std::variant<int, double>) -> std::string = inspect x -> std::string {\n"
        "    is int | double = \"number\";\n    is _ _ = \"text\";\n};\n", options);
    for (const auto& issue : result.diagnostics) UNSCOPED_INFO(issue.message);
    REQUIRE(result.diagnostics.size() == 1);
    CHECK(result.diagnostics.front().span.begin.line == 3);
}

TEST_CASE("a tuple pattern is not reported as a value when a later alternative does not parse",
          "[validation][recovery][inspect][hunt]") {
    auto options = cppfrontier::translation_options{};
    REQUIRE(options.experiments.enable("patterns"));
    const auto result = cppfrontier::translator{}.translate_source(
        "first: <T> (t: T) -> std::string = inspect t -> std::string {\n"
        "    is (a, b, c) = \"triple\";\n    is (a, b) = \"pair \" + std::to_string[a + b);\n"
        "    is _ = \"not a pair\";\n};\n", options);
    for (const auto& issue : result.diagnostics) UNSCOPED_INFO(issue.message);
    REQUIRE(result.diagnostics.size() == 1);
    CHECK(result.diagnostics.front().span.begin.line == 3);
}

TEST_CASE("flow errors are dropped in a function with a syntax error after a function expression",
          "[validation][recovery][hunt]") {
    CHECK(rejects_once("main: () = {\n    m: int;\n    k := :() = 1;\n    w := k();\n"
                       "    m = w +;\n    std::cout << m;\n}\n",
                       "incomplete-expression", 5, 11));
}

TEST_CASE("a directive after an unclosed brace is reported as the brace",
          "[validation][recovery][hunt]") {
    CHECK(rejects_once("main: () = {\n    f(b{ 1);\n}\n#define X 1\n", "unterminated-block", 1, 12));
}

TEST_CASE("a syntax error before a directive in a declaration is reported with it",
          "[validation][recovery][hunt]") {
    const auto result = translates("main: () = {\n    x := 1 +;\n#define Y 1\n}\n");
    REQUIRE(result.diagnostics.size() == 2);
    CHECK(result.diagnostics[0].code == "incomplete-expression");
    CHECK(result.diagnostics[1].message ==
          "a preprocessor directive cannot appear inside a Cpp2 declaration");
}

TEST_CASE("a range for whose parameter has no 'do' is reported at the parameter",
          "[validation][recovery][hunt]") {
    CHECK(rejects_once("main: () = {\n    for :std::vector<int> = (1, 2) (s) {\n"
                       "        std::cout << s;\n    }\n}\n",
                       "expected-for-do", 2, 36));
}

TEST_CASE("a brace left open is not reported with an earlier function expression",
          "[validation][recovery][hunt]") {
    CHECK(rejects_once("g: () -> int = :() -> int = 1;();\n"
                       "h: (n: int) -> int = n + std::vector<int{int)> {\n    is _ = 1;\n};\n",
                       "unmatched-open-brace", 2, 41));
}

TEST_CASE("a qualifier with no type in a template argument is reported at the qualifier",
          "[validation][recovery][hunt]") {
    const auto result = translates("\nf: (p: std::span<const >) -> int = 0;\n");
    REQUIRE(result.diagnostics.size() == 1);
    CHECK(result.diagnostics.front().code == "nested-wildcard");
    CHECK(result.diagnostics.front().span.begin.line == 2);
    CHECK(result.diagnostics.front().span.begin.column == 18);
    CHECK(result.diagnostics.front().message.starts_with(
        "'const' with no type after it deduces '_', which cannot be part of a template argument"));
}

TEST_CASE("a template argument list left open is reported at its '<'",
          "[validation][recovery][hunt]") {
    const auto message = [](const std::string& source) {
        const auto result = translates(source);
        return result.diagnostics.empty() ? std::string{} : result.diagnostics.front().message;
    };
    CHECK(rejects_once("f: (w: std::vector<int) = { }\n", "unexpected-type-token", 1, 19));
    CHECK(message("f: (w: std::vector<int) = { }\n") ==
          "expected '>' to close the template argument list");
    // A ';' ends the list, so a '>' in a later statement does not close it.
    const auto result = translates("main: () = {\n    w: std::vector<int; = (1, 2);\n"
                                   "    i := 2;\n    while i > 1 next i-- { }\n}\n");
    REQUIRE(!result.diagnostics.empty());
    CHECK(result.diagnostics.front().span.begin.line == 2);
    CHECK(result.diagnostics.front().span.begin.column == 19);
}

TEST_CASE("operator->* is declared and called by name, but is no Cpp2 operator",
          "[validation][hunt]") {
    const auto declared = cppfrontier::translator{}.translate_source(
        "P: type = { operator->*: (this, m: int) -> int = m; }\n"
        "main: () = { p: P = (); std::cout << p.operator->*(1); }\n");
    CHECK_FALSE(declared.has_errors());
    const auto applied = cppfrontier::translator{}.translate_source(
        "P: type = { operator->*: (this, m: int) -> int = m; }\n"
        "main: () = { p: P = (); std::cout << (p ->* 1); }\n");
    REQUIRE_FALSE(applied.diagnostics.empty());
    CHECK(applied.diagnostics.front().code == "incomplete-expression");
}

TEST_CASE("a do loop's next clause after its condition says it comes before 'while'",
          "[validation][hunt]") {
    CHECK(rejects_once("main: () = {\n    i := 0;\n    do {\n        i++;\n    } while i < 2 next i++;\n}\n",
                       "do-next-after-condition", 5, 19));
    // A variable named `next` is not a clause.
    CHECK(translates("main: () = {\n    next := 0;\n    do { next++; } while next < 2;\n}\n")
              .diagnostics.empty());
}

TEST_CASE("a form of an experiment that is not enabled names the experiment",
          "[validation][hunt]") {
    CHECK(rejects_once("f: (v: std::vector<int>) = { x := for v do (e) yield e * 2; }\n",
                       "experiment-form", 1, 35));
    CHECK(rejects_once("f: (p: std::pair<int, int>) = { (a, b) := p; }\n",
                       "experiment-form", 1, 33));
    CHECK(rejects_once("x: lazy int = 1;\n", "experiment-form", 1, 4));
    CHECK(rejects_once("f: () = { x: lazy int = 1; }\n", "experiment-form", 1, 14));
    CHECK(rejects_once("f: (o: std::optional<int>) -> int = {\n"
                       "    n := o as int else { return 0; }\n    return n;\n}\n",
                       "experiment-form", 2, 19));
    const auto bound = translates("f: (v: std::variant<int, double>) -> int = {\n"
                                  "    if v is int as n { return n; }\n    return 0;\n}\n");
    REQUIRE(bound.diagnostics.size() == 1);
    CHECK(bound.diagnostics.front().message ==
          "mixed 'is' and 'as' are not allowed; add parentheses, or enable "
          "'-experiment=condition-bindings' to bind 'n'");
    CHECK(translates("f: (v: int) -> bool = v is int as bool;\n").diagnostics.front().message ==
          "mixed 'is' and 'as' are not allowed; add parentheses");
    // `for` without `yield`, `lazy` as a type name, and `else` without `as` keep their errors.
    CHECK(rejects_once("f: (v: std::vector<int>) = { x := for v do (e) e; }\n",
                       "statement-as-initializer", 1, 35));
    CHECK(translates("lazy: type = { }\nf: () = { x: lazy = (); }\n").diagnostics.empty());
    CHECK_FALSE(has_diagnostic(translates("f: () -> int = {\n    n := 1\n"
                                          "    if true { } else { }\n    return n;\n}\n"),
                               "experiment-form"));
}

TEST_CASE("an unclosed '{' names the inner '{' that indentation shows open",
          "[validation][hunt]") {
    const auto message = [](const std::string& source) {
        const auto result = translates(source);
        REQUIRE(result.diagnostics.size() == 1);
        CHECK(result.diagnostics.front().code == "unterminated-block");
        return result.diagnostics.front().message;
    };
    CHECK(message("main: () = {\n    x := 1;\n    if x > 0 {\n        x++;\n    x--;\n}\n") ==
          "expected '}' to close the '{' on line 1 - the indentation of line 5 suggests that "
          "the '{' on line 3 is missing its '}'");
    // A '}' left of its '{' line shows it open; of the blocks that line shows open, the
    // innermost is named.
    CHECK(message("N: namespace = {\nf: () = {\n    x := 1;\n    while x < 3 {\n        x++;\n}\n}\n") ==
          "expected '}' to close the '{' on line 1 - the indentation of line 6 suggests that "
          "the '{' on line 4 is missing its '}'");
    // Blocks indented as they nest name nothing more.
    CHECK(message("main: () = {\n    if true {\n        x := 1;\n    } else { }\n") ==
          "expected '}' to close the '{' on line 1");
    // A namespace's members may be indented as the namespace.
    CHECK(message("A: namespace = {\nB: namespace = {\nT: type = {\n    f: () = {\n"
                  "        x := 1;\n\n    g: () = { }\n}\n}\n}\n") ==
          "expected '}' to close the '{' on line 1 - the indentation of line 7 suggests that "
          "the '{' on line 4 is missing its '}'");
    // A function expression's blocks are read where they are written.
    CHECK(message("g: () = {\n    l := :() = {\n        while true {\n"
                  "            if f() { return; }\n    };\n    h();\n}\n\nk: () = { }\n") ==
          "expected '}' to close the '{' on line 1 - the indentation of line 5 suggests that "
          "the '{' on line 3 is missing its '}'");
    // A function expression of an earlier declaration shows nothing open.
    CHECK(message("f: () = {\n    g(:() = {\n        x := 1;\n    });\n}\n"
                  "main: () = {\n    x := 1;\n") ==
          "expected '}' to close the '{' on line 6");
    // A line that shows the reported '{' itself open ends the search.
    CHECK(message("T: type = {\n    f: () = {\n        x := 1;\n    }\n"
                  "g: () = {\n    if true {\n    x := 1;\n    }\n}\n") ==
          "expected '}' to close the '{' on line 1");
    // A line that begins in a block comment is indented as the comment.
    CHECK(message("T: type = {\n    f: () = { }\n    /* a type\n"
                  "       after a comment */ U: type = {\n        g: () = { }\n    }\n"
                  "    h: () = {\n        x := 1;\n    y := 2;\n}\n") ==
          "expected '}' to close the '{' on line 1 - the indentation of line 9 suggests that "
          "the '{' on line 7 is missing its '}'");
    // A line that a raw string continues is indented as the raw string.
    CHECK(message("main: () = {\n    s := R\"(a\nb)\";\n    if true {\n        x := 1;\n"
                  "    x := 2;\n}\n") ==
          "expected '}' to close the '{' on line 1 - the indentation of line 6 suggests that "
          "the '{' on line 4 is missing its '}'");
}

TEST_CASE("an unclosed '{' inside a bracket left open is the error while a function "
          "expression's body is typed", "[validation][hunt]") {
    const auto errors = [](const std::string& source) {
        auto result = std::vector<std::string>{};
        for (const auto& value : translates(source).diagnostics) {
            result.push_back(std::to_string(value.span.begin.line) + ":" +
                             std::to_string(value.span.begin.column) + ": " + value.message);
        }
        return result;
    };
    CHECK(errors("f: (s: int) -> int = g(:(x) -> int = {\n    y := x;\n"
                 "    if y { return 1; }\n") ==
          std::vector<std::string>{"1:38: expected '}' to close the '{' on line 1"});
    // A function expression's declaration, which follows the source's tokens, is not
    // part of a bracket left open.
    CHECK(errors("v: int = g(:(x) -> int = {\n    return x;\n}\nmain: () = { }\n") ==
          std::vector<std::string>{
              "4:1: unexpected text 'main' after an expression - is an operator or ';' missing?"});
    CHECK(errors("v: int = g(:() = { x := 1; }\n") ==
          std::vector<std::string>{"1:11: expected ')'"});
}

TEST_CASE("Cpp1 qualifiers and template parameters, arrow alternatives and const locals "
          "name their Cpp2 forms", "[validation][hunt]") {
    const auto message = [](const std::string& source) {
        const auto result = translates(source);
        REQUIRE(result.diagnostics.size() == 1);
        return result.diagnostics.front().code + ": " + result.diagnostics.front().message;
    };
    CHECK(message("S: type = { get: (this) const -> int = 1; }\n") ==
          "cpp1-specifier: 'const' after the parameters is Cpp1 - a 'this' parameter is passed "
          "'in', as '(this)', unless it is '(inout this)'");
    CHECK(message("B: type = { f: (virtual this) -> int = 1; }\n"
                  "D: type = { this: B = (); f: (this) override -> int = 2; }\n") ==
          "cpp1-specifier: 'override' after the parameters is Cpp1 - it is written on a member "
          "function's 'this' parameter, as '(override this)'");
    CHECK(message("f: <typename T> (x: T) -> T = x;\n") ==
          "invalid-template-parameter: 'typename T' is Cpp1 - write '<T>' or '<T: type>'");
    CHECK(message("f: (x: int) -> int = inspect x -> int { 1 => 10; is _ = 0; };\n") ==
          "invalid-inspect: an alternative is 'is pattern = value', as 'is 1 = 10'");
    CHECK(message("f: () = { const x := 1; }\n") ==
          "cpp1-specifier: 'const' is part of a type, written after the ':', as "
          "'x: const _ = value'");
    const auto result = checked("f: () = { _ = int(3.5); }\n");
    REQUIRE(result.diagnostics.size() == 1);
    CHECK(result.diagnostics.front().code + ": " + result.diagnostics.front().message ==
          "narrowing-assignment: '3.5' is floating-point, so converting it to integer type int "
          "narrows - write 'unchecked_narrow<int>(3.5)' to convert the truncated value");
}
