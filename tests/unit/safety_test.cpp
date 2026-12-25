#include <catch2/catch_all.hpp>
#include <cppfrontier/pipeline.hpp>
#include <cppfrontier/translator.hpp>

#include <algorithm>
#include <cstring>
#include <memory>
#include <string>
#include <string_view>
#include <type_traits>
#include <variant>
#include <vector>

#include "emit_support.hpp"
#include "test_support.hpp"
#include "../support/typed_translation.hpp"

TEST_CASE("empty initializers are diagnosed for every local type", "[safety][initializers]") {
    for (const auto type : {"int", "std::string", "std::vector<int>", "Widget"}) {
        const auto result = cppfrontier::translator{}.translate_source(
            std::string{"main: () = { value: "} + type + " = ; }\n");
        INFO(type);
        INFO(result.cpp1);
        CHECK(result.has_errors());
        CHECK(result.cpp1.empty());
        CHECK(std::any_of(result.diagnostics.begin(), result.diagnostics.end(),
            [](const auto& diagnostic) { return diagnostic.code == "missing-initializer"; }));
    }
}

TEST_CASE("uninitialized function locals are legal when assigned before use",
          "[safety][initializers]") {
    const auto result = cppfrontier::translator{}.translate_source(
        "main: () -> int = { value: int; value = 42; return value; }\n");

    INFO(result.cpp1);
    CHECK_FALSE(result.has_errors());
}

TEST_CASE("uninitialized locals use deferred construction",
          "[safety][initializers][deferred]") {
    const auto result = cppfrontier::translator{}.translate_source(
        "main: () -> int = { value: i16; value = 3; return value; }\n");

    INFO(result.cpp1);
    CHECK_FALSE(result.has_errors());
    CHECK(result.cpp1.find("cpp2::impl::deferred_init<short> value") != std::string::npos);
    CHECK(result.cpp1.find("value.construct(std::type_identity_t<short>{3})") != std::string::npos);
}

TEST_CASE("deferred locals cannot be read before construction",
          "[safety][initializers][deferred][diagnostics]") {
    const auto result = cppfrontier::translator{}.translate_source(
        "main: () -> int = { value: int; return value + 1; }\n");
    INFO(result.cpp1);
    CHECK(result.has_errors());
    CHECK(result.cpp1.empty());
    CHECK(std::any_of(result.diagnostics.begin(), result.diagnostics.end(),
        [](const auto& diagnostic) {
            return diagnostic.code == "use-before-initialization";
        }));
}

TEST_CASE("deferred locals must be initialized on every path",
          "[safety][initializers][deferred][diagnostics]") {
    for (const auto source : {"f: () = { value: int; }\n"}) {
        const auto result = cppfrontier::translator{}.translate_source(source);
        INFO(source);
        INFO(result.cpp1);
        CHECK(result.has_errors());
        CHECK(result.cpp1.empty());
        CHECK(std::any_of(result.diagnostics.begin(), result.diagnostics.end(),
            [](const auto& diagnostic) {
                return diagnostic.code == "use-before-initialization";
            }));
    }
}

TEST_CASE("an uninitialized local is reported as never initialized",
          "[safety][initializers][deferred][diagnostics][upstream-1288]") {
    const auto message = [](const std::string& source) {
        const auto result = cppfrontier::translator{}.translate_source(source);
        return result.diagnostics.empty() ? std::string{} : result.diagnostics.front().message;
    };
    CHECK(message("main: () = { x: int; }\n") == "local variable x is never initialized");
    CHECK(message("f: (c: bool) = { x: int; if c { x = 1; } }\n").find(
              "local variable x") != std::string::npos);
}

TEST_CASE("an out argument initializes a deferred local",
          "[safety][initializers][deferred][out]") {
    const auto result = cppfrontier::translator{}.translate_source(
        "fill: (out value: int) = { value = 1; }\n"
        "main: () -> int = { value: int; fill(out value); return value; }\n");
    INFO(result.cpp1);
    for (const auto& diagnostic : result.diagnostics) {
        INFO(diagnostic.code << ": " << diagnostic.message);
    }
    CHECK_FALSE(result.has_errors());
}

TEST_CASE("an out argument initializes only where it is certainly evaluated",
          "[safety][initializers][deferred][out][review]") {
    const auto prefix = std::string{
        "f: (out x: int) -> bool = { x = 1; return true; }\n"
        "main: () = {\n"
        "    x: int;\n"
        "    b := std::rand() < 0;\n"
        "    v := std::rand() % 2;\n"};
    const auto first = [&](const std::string& body) {
        const auto result = cppfrontier::translator{}.translate_source(prefix + body + "}\n");
        return result.diagnostics.empty() ? cppfrontier::diagnostic{} : result.diagnostics.front();
    };
    for (const auto* body : {"    if b && f(out x) { }\n    std::cout << x;\n",
                             "    _ = b || f(out x);\n    std::cout << x;\n",
                             "    _ = inspect v -> bool { is 1 = f(out x); is _ = false; };\n"
                             "    std::cout << x;\n",
                             "    _ = b && f(out x);\n    x = 2;\n"}) {
        CAPTURE(body);
        const auto diagnostic = first(body);
        CHECK(diagnostic.code == "use-before-initialization");
        CHECK(diagnostic.message.find("an 'out' argument after '&&' or '||'") != std::string::npos);
        CHECK(diagnostic.span.begin.line == 7);
    }
    for (const auto* body : {"    if f(out x) && b { }\n    std::cout << x;\n",
                             "    _ = inspect v -> bool { is 1 = f(out x); is _ = f(out x); };\n"
                             "    std::cout << x;\n"}) {
        CAPTURE(body);
        CHECK(first(body).message.empty());
    }
}

TEST_CASE("an out argument initializes the reads sequenced after it",
          "[safety][initializers][deferred][out]") {
    const auto prefix = std::string{
        "f: (out x: int) -> int = { x = 1; return 2; }\n"
        "main: () = {\n"
        "    a: int;\n"
        "    b: int;\n"
        "    c := std::rand() < 0;\n"
        "    v: std::vector<int> = (0, 0, 0);\n"};
    const auto codes = [&](const std::string& body) {
        const auto result = cppfrontier::translator{}.translate_source(prefix + body + "}\n");
        auto found = std::vector<std::string>{};
        for (const auto& diagnostic : result.diagnostics) {
            found.push_back(std::to_string(diagnostic.span.begin.line) + " " + diagnostic.code);
        }
        return found;
    };
    // `<<`, `>>`, `&&`, `||` and a list evaluate left to right, and an
    // assignment its right operand first.
    for (const auto* body : {"    std::cout << f(out a) << a;\n    b = 1;\n",
                             "    w: std::vector<int> = (f(out a), a);\n    b = 1;\n",
                             "    _ = f(out a) == 2 && a == 1;\n    b = 1;\n",
                             "    v[a] = f(out a);\n    b = 1;\n",
                             "    _ = inspect f(out a) -> int { is 2 = a; is _ = 0; };\n"
                             "    b = 1;\n",
                             "    b = f(out a);\n"}) {
        CAPTURE(body);
        CHECK(codes(body) == std::vector<std::string>{});
    }
    // Unsequenced operands, a read before the `out` argument, and one that
    // may be evaluated without it.
    for (const auto* body : {"    _ = f(out a) + a;\n    b = 1;\n",
                             "    std::cout << a << f(out a);\n    b = 1;\n",
                             "    _ = (c && f(out a) == 2) || a == 1;\n    b = 1;\n"}) {
        CAPTURE(body);
        CHECK(codes(body) == std::vector<std::string>{"7 use-before-initialization"});
    }
    // The read follows the `out` argument whenever it is evaluated; the
    // argument still initializes `a` on some paths only, and `b` never.
    CHECK(codes("    _ = c && f(out a) == 2 && a == 1;\n") ==
          std::vector<std::string>{"3 use-before-initialization", "4 use-before-initialization"});
    // `a = f(out b)` initializes `b` first, against the declaration order.
    CHECK(codes("    a = f(out b);\n") == std::vector<std::string>{"7 initialization-order"});
}

TEST_CASE("an operand that passes an out argument on every path initializes the later reads",
          "[safety][initializers][deferred][out][hunt]") {
    const auto prefix = std::string{
        "f: (out x: int) -> bool = { x = 1; return true; }\n"
        "main: () = {\n"
        "    a: int;\n"
        "    c := std::rand() < 0;\n"
        "    v := std::rand() % 2;\n"};
    const auto codes = [&](const std::string& body) {
        const auto result = cppfrontier::translator{}.translate_source(prefix + body + "}\n");
        auto found = std::vector<std::string>{};
        for (const auto& diagnostic : result.diagnostics) {
            found.push_back(std::to_string(diagnostic.span.begin.line) + " " + diagnostic.code);
        }
        return found;
    };
    for (const auto* body : {
             "    _ = (inspect v -> bool { is 1 = f(out a); is _ = f(out a); }) && a == 1;\n",
             "    if (inspect v -> bool { is 1 = f(out a); is _ = f(out a); }) || a == 1 { }\n",
             "    _ = inspect (inspect v -> bool { is 1 = f(out a); is _ = f(out a); }) -> int "
             "{ is true = a; is _ = 0; };\n"}) {
        CAPTURE(body);
        CHECK(codes(body) == std::vector<std::string>{});
    }
    // The read follows the inspect whenever it is evaluated; `a` is still
    // initialized on some paths only.
    CHECK(codes("    _ = c && (inspect v -> bool { is 1 = f(out a); is _ = f(out a); })"
                " && a == 1;\n") == std::vector<std::string>{"3 use-before-initialization"});
    // An operand skipped by `&&` or `||`, or an alternative without the
    // `out` argument, leaves a path on which it is not evaluated.
    for (const auto* body : {
             "    _ = (c && f(out a)) || a == 1;\n    a = 2;\n",
             "    _ = (c || f(out a)) && a == 1;\n    a = 2;\n",
             "    _ = (inspect v -> bool { is 1 = f(out a); is _ = false; }) && a == 1;\n"
             "    a = 2;\n",
             "    _ = (inspect v -> bool { is 1 = c || f(out a); is _ = f(out a); }) && a == 1;\n"
             "    a = 2;\n",
             "    _ = !(c && f(out a)) && a == 1;\n    a = 2;\n",
             "    _ = (inspect v -> bool { is 1 = f(out a); is _ = f(out a); }) == (a == 1);\n"}) {
        CAPTURE(body);
        CHECK(codes(body) == std::vector<std::string>{"6 use-before-initialization"});
    }
}

TEST_CASE("grouping the operands of && and || does not change what out arguments initialize",
          "[safety][initializers][deferred][out][hunt]") {
    const auto prefix = std::string{
        "f: (out x: int) -> bool = { x = 1; return true; }\n"
        "main: () = {\n"
        "    a: int;\n"
        "    c := std::rand() < 0;\n"
        "    v := std::rand() % 2;\n"};
    const auto codes = [&](const std::string& body) {
        const auto result = cppfrontier::translator{}.translate_source(prefix + body + "}\n");
        auto found = std::vector<std::string>{};
        for (const auto& diagnostic : result.diagnostics) {
            found.push_back(std::to_string(diagnostic.span.begin.line) + " " + diagnostic.code);
        }
        return found;
    };
    // The read is reached only when the earlier operand was true (`&&`) or
    // false (`||`), which means the `out` argument was evaluated; `a` is
    // still initialized on some paths only.
    for (const auto* body : {
             "    _ = (c && f(out a)) && a == 1;\n    a = 2;\n",
             "    _ = (c || !f(out a)) || a == 1;\n    a = 2;\n",
             "    _ = !(!c || !f(out a)) && a == 1;\n    a = 2;\n",
             "    _ = (inspect v -> bool { is 1 = c && f(out a); is _ = f(out a); }) && a == 1;\n"
             "    a = 2;\n",
             "    _ = (c && (inspect v -> bool { is 1 = f(out a); is _ = f(out a); })) && a == 1;\n"
             "    a = 2;\n"}) {
        CAPTURE(body);
        CHECK(codes(body) == std::vector<std::string>{"7 use-before-initialization"});
    }
    // An `if` branch selected by the outcome, through an inspect.
    CHECK(codes("    if c && (inspect v -> bool { is 1 = f(out a); is _ = f(out a); }) {\n"
                "        _ = a;\n    }\n    else { std::abort(); }\n").empty());
    CHECK(codes("    if c && (inspect v -> bool { is 1 = f(out a); is _ = f(out a); }) { }\n"
                "    else { _ = a; }\n") == std::vector<std::string>{"7 use-before-initialization"});
}

TEST_CASE("a path that throws needs no local initialized",
          "[safety][initializers][deferred][out][review]") {
    for (const auto* source : {
             "f: (out x: int) = { throw(1); }\n",
             "parse: (s: std::string, out v: int) = {\n"
             "    if !s.empty() { v = 1; return; }\n"
             "    throw(std::runtime_error(\"empty\"));\n"
             "}\n",
             "parse: (s: std::string) -> (v: int) = {\n"
             "    if !s.empty() { v = 1; return; }\n"
             "    throw(std::runtime_error(\"empty\"));\n"
             "}\n",
             "f: (c: bool) = {\n"
             "    x: int;\n"
             "    if c { x = 1; std::cout << x; return; }\n"
             "    throw(1);\n"
             "}\n",
             "f: (c: bool) = { if c { y: int; throw(1); } }\n"}) {
        CAPTURE(source);
        const auto result = cppfrontier::translator{}.translate_source(source);
        for (const auto& diagnostic : result.diagnostics) INFO(diagnostic.message);
        CHECK_FALSE(result.has_errors());
    }
    // A path that returns still needs it.
    CHECK(cppfrontier::translator{}.translate_source(
              "f: (c: bool, out x: int) = { if c { return; } throw(1); }\n").has_errors());
}

TEST_CASE("a function that returns a value returns on every path", "[safety][returns]") {
    const auto errors = [](const std::string& source) {
        auto result = std::vector<std::string>{};
        for (const auto& diagnostic : cppfrontier::translator{}.translate_source(source).diagnostics) {
            if (diagnostic.severity != cppfrontier::diagnostic_severity::error) continue;
            result.push_back(std::to_string(diagnostic.span.begin.line) + ":" +
                             std::to_string(diagnostic.span.begin.column) + " " + diagnostic.code +
                             " " + diagnostic.message);
        }
        return result;
    };
    const auto prelude = std::string{"g: () -> bool = true;\n"};
    for (const auto* source : {
             "f: (b: bool) -> int = { if b { return 1; } return 0; }\n",
             "f: (b: bool) -> int = { if b { return 1; } else { return 2; } }\n",
             "f: () -> int = { throw(1); }\n",
             "f: () -> int = { while true { if g() { return 1; } } }\n",
             "f: () -> int = { do { if g() { return 1; } } while true; }\n",
             "f: () -> int = { while true { while true { break; } if g() { return 1; } } }\n",
             "f: () -> int = { try { return 1; } catch (_) { return 2; } }\n",
             "f: () -> int = { { return 1; } }\n",
             "f: () -> forward_ref _ = { if g() { throw(1); } return std::cout; }\n",
             "f: () -> void = { }\n",
             "f: () = { }\n",
             "f: () -> _ = { }\n",
             "f: () -> _ = { if g() { return 1; } }\n",
             "f: <T> () -> _ = { if constexpr std::is_integral_v<T> { return 1; } }\n",
             "f: <T> () -> std::void_t<decltype(T().f())> = { }\n",
             "main: () -> int = { }\n",
             "f: () -> (r: int) = { r = 1; }\n",
             "f: () -> int = 1;\n",
             "f: (out x: int) = { std::exit(1); }\n",
             "[[noreturn]] void die(const char* message);\n"
             "f: () -> int = { if g() { return 1; } die(\"no\"); }\n",
             "namespace n { [[noreturn]]\nvoid fail(); }\n"
             "f: () -> int = { n::fail(); }\n",
             "using std::quick_exit;\nf: () -> int = { if g() { return 1; } quick_exit(1); }\n"}) {
        CAPTURE(source);
        CHECK(errors(prelude + source).empty());
    }
    for (const auto* name : {"std::terminate", "std::abort", "std::exit", "std::quick_exit",
                             "std::_Exit", "std::unreachable", "cpp2::report_and_terminate"}) {
        CAPTURE(name);
        const auto arguments = std::string_view{name}.ends_with("xit") ||
                std::string_view{name}.ends_with("_Exit") ? "1"
            : std::string_view{name}.starts_with("cpp2") ? "\"group\"" : "";
        CHECK(errors(prelude + "f: () -> int = { if g() { return 1; } " + name + "(" + arguments +
                     "); }\n").empty());
    }
    const auto message = std::string{" missing-return not every path returns a value"};
    for (const auto* source : {
             "f: (b: bool) -> int = {\n    if b { return 1; }\n}\n",
             "f: () -> int = {\n    while true { if g() { break; } if g() { return 1; } }\n}\n",
             "f: () -> int = {\n    outer: while true { while true { break outer; } return 1; }\n}\n",
             "f: () -> int = {\n    while g() { return 1; }\n}\n",
             "f: () -> int = {\n    v: std::vector<int> = (); for v do (x) { return x; }\n}\n",
             "f: () -> int = {\n    try { return 1; } catch (_) { }\n}\n",
             "n: int = 0;\nf: () -> forward int = {\n    if g() { return n; }\n    std::abs(1);\n}\n",
             "[[noreturn]] void die();\nf: () -> int = {\n    if g() { return 1; }\n    other();\n}\n",
             "f: () -> int = {\n    abort := :() = { };\n    if g() { return 1; }\n    abort();\n}\n",
             "exit: (c: int) = { }\nf: () -> int = {\n    if g() { return 1; }\n    exit(1);\n}\n"}) {
        CAPTURE(source);
        const auto line = std::to_string(std::count(source, source + std::strlen(source), '\n') + 1);
        CHECK(errors(prelude + source) == std::vector<std::string>{line + ":1" + message});
    }
    // A body with no return of a value is checked when its result type is
    // visibly not `void`: a fundamental type, a pointer, or a type the
    // translation unit declares, also through its aliases.
    for (const auto* source : {
             "f: () -> int = {\n    g();\n}\n",
             "f: () -> int = {\n}\n",
             "f: () -> *int = {\n    g();\n}\n",
             "T: type = { }\nf: () -> T = {\n    g();\n}\n",
             "T: type = { }\nA: type == T;\nf: () -> A = {\n    g();\n}\n",
             "n: namespace = { T: type = { } }\nf: () -> n::T = {\n    g();\n}\n"}) {
        CAPTURE(source);
        const auto line = std::to_string(std::count(source, source + std::strlen(source), '\n') + 1);
        CHECK(errors(prelude + source) == std::vector<std::string>{line + ":1" + message});
    }
    for (const auto* source : {"V: type == void;\nf: () -> V = { g(); }\n",
                               "f: () -> void = { g(); }\n", "f: () -> std::string = { g(); }\n",
                               "f: <T> () -> T = { g(); }\n", "f: () -> std::void_t<int> = { g(); }\n"}) {
        CAPTURE(source);
        CHECK(errors(prelude + source).empty());
    }
    // A function expression is checked as a function is.
    CHECK(errors(prelude + "f: () = {\n    h := :() -> int = {\n        if g() { return 1; }\n"
                           "    };\n    _ = h;\n}\n") == std::vector<std::string>{"5:5" + message});
}

TEST_CASE("initialization diagnostics point at the use", "[safety][initializers][review]") {
    const auto span_of = [](const std::string& source) {
        const auto result = cppfrontier::translator{}.translate_source(source);
        REQUIRE_FALSE(result.diagnostics.empty());
        return result.diagnostics.front().span.begin;
    };
    const auto call = span_of("f: (a: int, b: int) -> int = a + b;\n"
                              "main: () = {\n    x: int;\n    std::cout << f(1,\n        x);\n}\n");
    CHECK(call.line == 5);
    CHECK(call.column == 9);
    const auto initializer = span_of("main: () = { x: int; y := 1 + x; }\n");
    CHECK(initializer.column == 31);
    const auto returned = span_of("f: () -> int = { x: int; return 1 + x; }\n");
    CHECK(returned.column == 37);
    const auto order = span_of("main: () = { x: int; y: int; y = 1; x = 2; }\n");
    CHECK(order.column == 30);
}

TEST_CASE("a constructor reads only the members initialized before",
          "[safety][initializers][members]") {
    const auto reads = [](const std::string& body) {
        const auto result = cppfrontier::translator{}.translate_source(
            "X: type = {\n    x: int;\n    y: int;\n    z: int = 5;\n"
            "    operator=: (out this, a: int) = { " + body + " }\n}\n"
            "main: () = { v: X = (1); }\n");
        auto found = std::vector<std::string>{};
        for (const auto& diagnostic : result.diagnostics) {
            if (diagnostic.code == "use-before-initialization") {
                found.push_back(diagnostic.message.substr(0, diagnostic.message.find(" is")) +
                                "@" + std::to_string(diagnostic.span.begin.column));
            }
        }
        return found;
    };
    CHECK(reads("x = y; y = 2;") == std::vector<std::string>{"member y@43"});
    CHECK(reads("x = this.y; y = 2;") == std::vector<std::string>{"member y@43"});
    CHECK(reads("x = x + 1; y = 2;") == std::vector<std::string>{"member x@43"});
    CHECK(reads("x = \"(y)$\"; y = 2;") == std::vector<std::string>{"member y@45"});
    CHECK(reads("x = 1; y = x + a; z = y; std::cout << y;").empty());
    // A member with a default initializer is initialized at its position too.
    CHECK(reads("x = 1; y = x + z + a; z = y;") == std::vector<std::string>{"member z@54"});
    CHECK(reads("x = z; y = 2;") == std::vector<std::string>{"member z@43"});
    CHECK(reads("x = sizeof(y); y = 2;").empty());
    CHECK(reads("x = 1; y = 2; x = y;").empty());
    // A function expression there captures `this` to name a member.
    CHECK(reads("x = :() -> int = y;(); y = 2;") == std::vector<std::string>{"member y@56"});
    CHECK(reads("x = :() -> int = :() -> int = this.y;();(); y = 2;") ==
          std::vector<std::string>{"member y@69"});
    CHECK(reads("x = 1; y = :() -> int = x + a$;();").empty());
    // Preconditions are checked before any member is initialized.
    const auto pre = cppfrontier::translator{}.translate_source(
        "X: type = { n: int = 0; operator=: (out this, a: int) pre(n == a) = { n = a; }\n"
        "    f: (this) pre(n >= 0) = { } }\n");
    CHECK(std::count_if(pre.diagnostics.begin(), pre.diagnostics.end(), [](const auto& value) {
        return value.code == "use-before-initialization";
    }) == 1);
    // A parameter hides the member.
    const auto hidden = cppfrontier::translator{}.translate_source(
        "X: type = { x: int; y: int; operator=: (out this, y: int) = { x = y; this.y = y; } }\n");
    CHECK_FALSE(hidden.has_errors());
    // A copy constructor copies the members it does not set in declaration order.
    const auto copy = cppfrontier::translator{}.translate_source(
        "X: type = { x: int; y: int; operator=: (out this, that) = { x = y; } }\n");
    CHECK(std::any_of(copy.diagnostics.begin(), copy.diagnostics.end(), [](const auto& value) {
        return value.code == "use-before-initialization";
    }));
}

TEST_CASE("an argument list of 16000 items translates in linear time", "[safety][review][scaling]") {
    // Four times the items take about four times as long; a quadratic pass takes 16.
    const auto run = [](int items) {
        auto source = std::string{"f: (args...) = { }\nmain: () = { a := 1; b := 2; f("};
        for (auto index = 0; index < items; ++index) source += index == 0 ? "a + b" : ", a + b";
        source += "); }\n";
        return [source = std::move(source)] {
            CHECK_FALSE(cppfrontier::translator{}.translate_source(source).has_errors());
        };
    };
    const auto [small, large] = test_support::least_seconds(run(4000), run(16000));
    INFO(small << " s for 4000 items, " << large << " s for 16000");
    CHECK(large < 8 * small);
}

TEST_CASE("local type aliases are not deferred objects",
          "[safety][aliases][initializers]") {
    const auto result = cppfrontier::translator{}.translate_source(
        "main: () -> int = {\n"
        "    t1: type == bool;\n"
        "    value: t1 = true;\n"
        "    return value;\n"
        "}\n");
    INFO(result.cpp1);
    for (const auto& diagnostic : result.diagnostics) {
        INFO(diagnostic.code << ": " << diagnostic.message);
    }
    CHECK_FALSE(result.has_errors());
}

TEST_CASE("deferred locals in nested scopes do not leak to the outer scope",
          "[safety][initializers][deferred][scope]") {
    const auto result = cppfrontier::translator{}.translate_source(
        "f: () -> int = {\n"
        "    value: int = 1;\n"
        "    { value: int; value = 2; }\n"
        "    return value;\n"
        "}\n");
    INFO(result.cpp1);
    for (const auto& diagnostic : result.diagnostics) {
        INFO(diagnostic.code << ": " << diagnostic.message);
    }
    CHECK_FALSE(result.has_errors());
}

TEST_CASE("partial branch initialization cannot be completed by assignment",
          "[safety][initializers][deferred][branches]") {
    const auto result = cppfrontier::translator{}.translate_source(
        "f: () = {\n"
        "    value: int;\n"
        "    if true { value = 1; }\n"
        "    value = 2;\n"
        "}\n");
    INFO(result.cpp1);
    CHECK(result.has_errors());
    CHECK(result.cpp1.empty());
    CHECK(std::any_of(result.diagnostics.begin(), result.diagnostics.end(),
        [](const auto& diagnostic) {
            return diagnostic.code == "initialization-branch-mismatch";
        }));
}

TEST_CASE("an else-if that initializes on one branch is named by its if's line",
          "[safety][initializers][branches][hunt]") {
    const auto result = cppfrontier::translator{}.translate_source(
        "f: (c: int) = {\n"
        "    x: int;\n"
        "    if c > 3 { x = 1; }\n"
        "    else if c > 2 { x = 2; }\n"
        "    std::cout << x;\n"
        "}\n");
    REQUIRE(result.diagnostics.size() == 1);
    CHECK(result.diagnostics.front().span.begin.line == 2);
    CHECK(result.diagnostics.front().message ==
          "local variable x must be initialized on both branches or neither branch - the \"if\" "
          "on line 4 initializes it on one branch but not the other");
}

TEST_CASE("all branch alternatives may initialize a deferred local",
          "[safety][initializers][deferred][branches]") {
    const auto result = cppfrontier::translator{}.translate_source(
        "main: () -> int = {\n"
        "    value: int;\n"
        "    if true { value = 1; }\n"
        "    else { value = 2; }\n"
        "    return value;\n"
        "}\n");
    INFO(result.cpp1);
    for (const auto& diagnostic : result.diagnostics) {
        INFO(diagnostic.code << ": " << diagnostic.message);
    }
    CHECK_FALSE(result.has_errors());
}

TEST_CASE("an inner shadow does not initialize an outer deferred local",
          "[safety][initializers][deferred][scope][shadowing]") {
    const auto result = cppfrontier::translator{}.translate_source(
        "f: () = {\n"
        "    value: int;\n"
        "    { value: int = 1; _ = value; }\n"
        "    _ = value;\n"
        "}\n");
    INFO(result.cpp1);
    CHECK(result.has_errors());
    CHECK(result.cpp1.empty());
    CHECK(std::any_of(result.diagnostics.begin(), result.diagnostics.end(),
        [](const auto& diagnostic) {
            return diagnostic.code == "use-before-initialization";
        }));
}

TEST_CASE("namespace-scope objects require initializers", "[safety][namespaces]") {
    const auto result = cppfrontier::translator{}.translate_source(
        "value: std::string;\n"
        "tools: namespace = { nested: std::vector<int>; }\n");

    INFO(result.cpp1);
    CHECK(result.has_errors());
    CHECK(result.cpp1.empty());
    CHECK(std::count_if(result.diagnostics.begin(), result.diagnostics.end(), [](const auto& diagnostic) {
        return diagnostic.code == "uninitialized-namespace-object";
    }) == 2);
}

TEST_CASE("type-scope data members may use a default initializer",
          "[safety][types][initializers]") {
    const auto result = cppfrontier::translator{}.translate_source(
        "Widget: type = { value: int; }\n");

    INFO(result.cpp1);
    CHECK_FALSE(result.has_errors());
    CHECK(result.cpp1.find("private: int value;") != std::string::npos);
}

TEST_CASE("type-scope objects require an explicit type", "[safety][types][diagnostics]") {
    for (const auto declaration : {"value;", "value: _;"}) {
        const auto result = cppfrontier::translator{}.translate_source(
            std::string{"Widget: type = { "} + declaration + " }\n");
        INFO(declaration);
        INFO(result.cpp1);
        CHECK(result.has_errors());
        CHECK(result.cpp1.empty());
        // `value: _;` is first an object with a deduced type and no initializer.
        CHECK(std::any_of(result.diagnostics.begin(), result.diagnostics.end(),
            [](const auto& diagnostic) {
                return diagnostic.code == "type-scope-object-requires-type" ||
                    diagnostic.code == "deduced-object-initializer";
            }));
    }
}

TEST_CASE("explicit auto is rejected in Cpp2 object declarations", "[safety][types][diagnostics]") {
    const auto result = cppfrontier::translator{}.translate_source(
        "Widget: type = { value: auto = 0; }\n");

    INFO(result.cpp1);
    CHECK(result.has_errors());
    CHECK(result.cpp1.empty());
    CHECK(std::any_of(result.diagnostics.begin(), result.diagnostics.end(),
        [](const auto& diagnostic) { return diagnostic.code == "cpp1-auto-type"; }));
}

TEST_CASE("uninitialized locals in namespace and member functions remain legal",
          "[safety][namespaces][types]") {
    const auto result = cppfrontier::translator{}.translate_source(
        "tools: namespace = {\n"
        "    helper: () -> int = { value: int; value = 1; return value; }\n"
        "}\n"
        "Widget: type = {\n"
        "    read: (this) -> int = { value: int; value = 2; return value; }\n"
        "}\n");

    INFO(result.cpp1);
    CHECK_FALSE(result.has_errors());
}

TEST_CASE("empty member initializers are diagnosed", "[safety][types][initializers]") {
    const auto result = cppfrontier::translator{}.translate_source(
        "Widget: type = { value: std::string = ; }\n");

    INFO(result.cpp1);
    CHECK(result.has_errors());
    CHECK(std::any_of(result.diagnostics.begin(), result.diagnostics.end(), [](const auto& diagnostic) {
        return diagnostic.code == "missing-initializer";
    }));
}

TEST_CASE("uninitialized locals cannot be initialized here, where the loop's next iteration would initialize it again - "
          "leave the loop after it, as by 'break', or initialize it before the loop",
          "[safety][initializers][loops]") {
    const auto result = cppfrontier::translator{}.translate_source(
        "f: () = {\n"
        "    value: int;\n"
        "    while true { value = 42; }\n"
        "}\n");

    INFO(result.cpp1);
    CHECK(result.has_errors());
    CHECK(result.cpp1.empty());
    CHECK(std::any_of(result.diagnostics.begin(), result.diagnostics.end(),
        [](const auto& diagnostic) { return diagnostic.code == "initialization-in-loop"; }));
}

TEST_CASE("a loop initializes a local that no next iteration would initialize again",
          "[safety][initializers][loops]") {
    const auto codes = [](const std::string& body) {
        auto result = std::vector<std::string>{};
        for (const auto& issue : cppfrontier::translator{}.translate_source(
                 "g: (out n: int) throws -> bool = { n = 1; return true; }\n"
                 "f: (c: bool) -> int = { x: int; " + body + " return x; }\n").diagnostics) {
            result.push_back(issue.code);
        }
        return result;
    };
    using list = std::vector<std::string>;
    // Every path from it leaves the loop.
    CHECK(codes("while true { if c { x = 1; break; } }").empty());
    CHECK(codes("while true { if c { continue; } x = 1; break; }").empty());
    CHECK(codes("while true { if c { x = 1; return x; } }").empty());
    CHECK(codes("while true { if c { x = 1; } else { x = 2; } break; }").empty());
    CHECK(codes("while true { try { _ = g(out x); break; } catch (_) { } }").empty());
    CHECK(codes("a: while true { while true { if c { x = 1; break a; } } }").empty());
    CHECK(codes("while true { while true { x = 1; break; } break; }").empty());
    CHECK(codes("do { x = 1; break; } while true;").empty());
    // One reaches the next iteration.
    CHECK(codes("while true { x = 1; if c { break; } }") == list{"initialization-in-loop"});
    CHECK(codes("while true { if g(out x) { break; } }") == list{"initialization-in-loop"});
    CHECK(codes("while true { if c && g(out x) { break; } }") == list{"initialization-in-loop"});
    CHECK(codes("while g(out x) { }") == list{"initialization-in-loop"});
    CHECK(codes("while true next x = 2 { if c { break; } }") == list{"initialization-in-loop"});
    CHECK(codes("a: while true { while true { x = 1; if c { continue a; } break a; } }") ==
          list{"initialization-in-loop"});
    CHECK(codes("while true { while true { x = 1; break; } }") == list{"initialization-in-loop"});
    CHECK(codes("do { x = 1; } while c;") == list{"initialization-in-loop"});
    // The loop may end without it.
    CHECK(codes("while c { x = 1; break; }") == list{"use-before-initialization"});
    CHECK(codes("for (1, 2) do (e) { if e == 1 { x = e; break; } }") == list{"use-before-initialization"});
}

TEST_CASE("an initialized local can be assigned inside a loop", "[safety][initializers][loops]") {
    const auto result = cppfrontier::translator{}.translate_source(
        "f: () = {\n"
        "    value: int;\n"
        "    value = 0;\n"
        "    while true { value = 42; }\n"
        "}\n");

    INFO(result.cpp1);
    CHECK_FALSE(result.has_errors());
}

TEST_CASE("a loop assignment is checked in either branch", "[safety][initializers][loops]") {
    const auto result = cppfrontier::translator{}.translate_source(
        "f: () = {\n"
        "    value: int;\n"
        "    if true { while true { value = 1; } }\n"
        "    else { value = 2; }\n"
        "    value = 3;\n"
        "}\n");

    INFO(result.cpp1);
    CHECK(result.has_errors());
    CHECK(result.cpp1.empty());
    CHECK(std::any_of(result.diagnostics.begin(), result.diagnostics.end(),
        [](const auto& diagnostic) { return diagnostic.code == "initialization-in-loop"; }));
}

TEST_CASE("division checks follow translation options", "[safety][division][options]") {
    const auto source = std::string{
        "main: () -> int = { divisor := 0; return 12 / divisor; }\n"};

    const auto checked = cppfrontier::translator{}.translate_source(source);
    INFO(checked.cpp1);
    REQUIRE_FALSE(checked.has_errors());
    CHECK(checked.cpp1.find("CPP2_ASSERT_NOT_ZERO") != std::string::npos);

    auto options = cppfrontier::translation_options{};
    options.check_division_by_zero = false;
    const auto unchecked = cppfrontier::translator{}.translate_source(source, options);
    INFO(unchecked.cpp1);
    REQUIRE_FALSE(unchecked.has_errors());
    CHECK(unchecked.cpp1.find("CPP2_ASSERT_NOT_ZERO") == std::string::npos);
}

TEST_CASE("named return values and out parameters are initialized before return",
          "[safety][initializers][named-returns][diagnostics]") {
    const auto message = [](const std::string& source) {
        const auto result = cppfrontier::translator{}.translate_source(source);
        return result.diagnostics.empty() ? std::string{} : result.diagnostics.front().message;
    };
    CHECK(message("f: (c: bool) -> (x: int) = { if c { return; } x = 1; }\n") ==
          "x must be initialized before 'return'");
    CHECK(message("f: (c: bool, out x: int) = { if c { return; } x = 1; }\n") ==
          "x must be initialized before 'return'");
    CHECK(message("f: () -> (x: int, y: int) = { x = 1; }\n") ==
          "named return value y is never initialized");
    CHECK(message("f: (c: bool) -> (x: int) = { if c { x = 1; return; } x = 2; }\n").empty());
    CHECK(message("f: (c: bool) = { x: int; if c { x = 1; return; } x = 2; _ = x; }\n").empty());
}

TEST_CASE("an if whose branches all return ends the body initialized from each branch",
          "[safety][initializers][named-returns][hunt]") {
    const auto message = [](const std::string& source) {
        const auto result = cppfrontier::translator{}.translate_source(source);
        return result.diagnostics.empty() ? std::string{} : result.diagnostics.front().message;
    };
    // From upstream's reflect.h2 `grab_until_impl`.
    CHECK(message("f: (c: bool, out x: int) -> bool = "
                  "{ if c { x = 1; return true; } else { x = 2; return false; } }\n").empty());
    CHECK(message("f: (c: bool) = { x: int; if c { x = 1; return; } else { x = 2; return; } }\n")
              .empty());
    CHECK(message("f: (c: bool) = { x: int; if c { return; } else { return; } }\n") ==
          "local variable x is never initialized");
}

TEST_CASE("a path that leaves does not join the initialization of a local",
          "[safety][initializers][deferred][hunt]") {
    const auto message = [](const std::string& source) {
        const auto result = cppfrontier::translator{}.translate_source(source);
        return result.diagnostics.empty() ? std::string{} : result.diagnostics.front().message;
    };
    CHECK(message("f: (c: bool) -> int = { x: int; if c { x = 1; return x; } return 0; }\n")
              .empty());
    CHECK(message("f: (c: bool) -> int = { x: int; if c { return 0; } else { x = 1; return x; } }\n")
              .empty());
    CHECK(message("f: (c: bool) = { x: int; if c { x = 1; return; } }\n") ==
          "local variable x must be initialized on every path");
    CHECK(message("f: () -> int = { x: int; return 0; }\n") ==
          "local variable x is never initialized");
    CHECK(message("f: (c: bool, out y: int) = { if c { y = 1; return; } }\n") ==
          "out parameter y must be initialized on every path");
    CHECK(message("f: () = { for (1, 2) do (i) { x: int; if i == 1 { x = i; _ = x; continue; } } }\n") ==
          "local variable x must be initialized on every path");
}

TEST_CASE("deferred locals cannot be read in conditions, parameters, captures or interpolations",
          "[safety][initializers][deferred][review]") {
    for (const auto* body : {
             "x: int; if x > 0 { } x = 1;",
             "x: int; while x > 0 { } x = 1;",
             "x: int; do { } while x > 0; x = 1;",
             "x: int; i := 0; while i < 1 next i += x { i++; } x = 1;",
             "x: int; for (x) do (e) { } x = 1;",
             "x: int; (copy y := x) { } x = 1;",
             "x: int; l := :() = x$; x = 1;",
             "x: int; s := \"(x)$\"; x = 1;",
         }) {
        const auto result = cppfrontier::translator{}.translate_source(
            std::string{"main: () = { "} + body + " }\n");
        INFO(body);
        CHECK(std::any_of(result.diagnostics.begin(), result.diagnostics.end(),
            [](const auto& diagnostic) { return diagnostic.code == "use-before-initialization"; }));
    }
    const auto condition = cppfrontier::translator{}.translate_source(
        "main: () = { x: int; if x > 0 { } x = 1; }\n");
    REQUIRE_FALSE(condition.diagnostics.empty());
    CHECK(condition.diagnostics.front().message ==
          "local variable x is used in a condition before it was initialized");
    for (const auto* body : {
             "x: int; if f(out x) { } _ = x;",
             "x: int; (copy y := 2) { x = y; } _ = x;",
             "x: int; x = 1; if x > 0 { _ = :() = x$; }",
         }) {
        const auto result = cppfrontier::translator{}.translate_source(
            std::string{"f: (out x: int) -> bool = { x = 1; return true; }\nmain: () = { "} +
            body + " }\n");
        INFO(body);
        CHECK_FALSE(result.has_errors());
    }
}

TEST_CASE("a comparison chain must be transitive", "[safety][comparisons][ports]") {
    const auto result = cppfrontier::translator{}.translate_source(
        "a: int = 1;\n"
        "ok: bool = a <= a < a == (a >= a > a);\n"
        "f: () -> bool = a != a != a;\n"
        "t: type = { m: bool = a > a < a; }\n"
        "g: () = { if a >= a <= a { } h := :(x: int) -> bool = a < x > a; }\n");

    const auto count = [&](std::string_view message) {
        return std::count_if(result.diagnostics.begin(), result.diagnostics.end(),
            [&](const auto& diagnostic) {
                return diagnostic.code == "comparison-chain" && diagnostic.message == message;
            });
    };
    CHECK(count("!= comparisons cannot appear in a comparison chain") == 1);
    CHECK(count("a comparison chain must be all < and <=, all > and >=, or all ==") == 3);
    CHECK(result.diagnostics.size() == 4);
}

TEST_CASE("comparison diagnostics point at the comparison", "[safety][comparisons][hunt]") {
    const auto result = cppfrontier::test::translate_typed(
        "main: () = {\n"
        "    a: u32 = 1;\n"
        "    b: i32 = 2;\n"
        "    x: bool =\n"
        "        (a < b);\n"
        "    _ = f(1,\n"
        "          b < b > b);\n"
        "    y := b < b > b;\n"
        "}\n");
    // A comparison chain is an error before Clang runs, so the typed check
    // of `a < b` runs only without them.
    REQUIRE(result.diagnostics.size() == 2);
    const auto at = [&](const cppfrontier::translation_result& value, std::size_t index) {
        const auto& found = value.diagnostics[index];
        return std::pair{found.span.begin.line, found.span.begin.column};
    };
    CHECK(result.diagnostics[0].code == "comparison-chain");
    CHECK(at(result, 0) == std::pair{7u, 11u});
    CHECK(at(result, 1) == std::pair{8u, 10u});
    const auto typed = cppfrontier::test::translate_typed(
        "main: () = {\n"
        "    a: u32 = 1;\n"
        "    b: i32 = 2;\n"
        "    x: bool =\n"
        "        (a < b);\n"
        "}\n");
    REQUIRE(typed.diagnostics.size() == 1);
    CHECK(typed.diagnostics[0].code == "mixed-sign-comparison");
    CHECK(at(typed, 0) == std::pair{5u, 10u});
}

TEST_CASE("mixed-sign comparisons are rejected in every expression a function evaluates",
          "[safety][comparisons][review]") {
    const auto result = cppfrontier::test::translate_typed(
        "f2: (i: int, u: u32) = { std::cout << \"(i < u)$\"; }\n"
        "f3: (i: int, u: u32) = { (copy b := i <= u) { std::cout << b; } }\n"
        "f4: (i: int, u: u32) pre(i > u) = { }\n"
        "f5: (i: int, u: u32) post(true, \"(i >= u)$\") = { }\n"
        "f7: (i: int, u: u32) = { assert(true, \"(u < i)$\"); }\n");
    auto lines = std::vector<std::uint32_t>{};
    for (const auto& diagnostic : result.diagnostics) {
        if (diagnostic.code == "mixed-sign-comparison") lines.push_back(diagnostic.span.begin.line);
    }
    CHECK(lines == std::vector<std::uint32_t>{1, 2, 3, 4, 5});
}

TEST_CASE("mixed-sign comparisons are rejected in a contract's group",
          "[safety][comparisons][contracts][hunt]") {
    const auto result = cppfrontier::test::translate_typed(
        "pick: (b: bool) -> *cpp2::contract_group = cpp2::testing&;\n"
        "f: (i: int, u: u32) pre<pick(i < u)*>(true) = { }\n"
        "g: (i: int, u: u32) = { assert<pick(u >= i)*>(true); }\n");
    auto spans = std::vector<std::pair<std::uint32_t, std::uint32_t>>{};
    for (const auto& diagnostic : result.diagnostics) {
        if (diagnostic.code == "mixed-sign-comparison") {
            spans.emplace_back(diagnostic.span.begin.line, diagnostic.span.begin.column);
        }
    }
    CHECK(spans == std::vector<std::pair<std::uint32_t, std::uint32_t>>{{2, 30}, {3, 37}});
}

TEST_CASE("an integer literal of a signed type compares with either signedness unless negated",
          "[safety][comparisons]") {
    const auto cpp1 = [](const std::string& source) {
        auto result = cppfrontier::test::translate_typed(source);
        INFO(result.cpp1);
        CHECK(result.diagnostics.empty());
        return result.cpp1;
    };
    const auto accepted = cpp1("f: (s: std::size_t, n: int) -> bool = {\n"
                               "    a := s > 0;\n"
                               "    b := 0 <= s < 10;\n"
                               "    c := n >= 1;\n"
                               "    d := s < (3);\n"
                               "    e := s > 0x10;\n"
                               "    return a && b && c && d && e;\n"
                               "}\n");
    for (const auto* text : {"auto a = cpp2::impl::cmp_greater_literal(s,cpp2::impl::zero);",
                             "[](auto&& _1){ return cpp2::impl::cmp_less_eq_literal(cpp2::impl::zero,_1) && "
                             "cpp2::impl::cmp_less_literal(_1,10); }(s)",
                             "auto c = cpp2::impl::cmp_greater_eq_literal(n,1);",
                             "cpp2::impl::cmp_less_literal(s,(3))", "cpp2::impl::cmp_greater_literal(s,0x10)"}) {
        CAPTURE(text);
        CHECK(accepted.find(text) != std::string::npos);
    }
    // A negated literal is checked as any operand, also a parenthesized one.
    CHECK(cpp1("f: (n: int) -> bool = n > (-1);\n").find("cpp2::impl::cmp_greater(n,(-1))") != std::string::npos);
    for (const auto* rejected : {"s > n", "n > 1u", "n > 0xFFFF'FFFF", "s > -1", "s != -1"}) {
        CAPTURE(rejected);
        const auto result = cppfrontier::test::translate_typed(
            "f: (s: std::size_t, n: int) -> bool = " + std::string{rejected} + ";\n");
        REQUIRE(result.diagnostics.size() == 1);
        CHECK(result.diagnostics.front().code == "mixed-sign-comparison");
    }
}

TEST_CASE("mixed-sign relational comparisons of known integer types are rejected",
          "[safety][comparisons]") {
    const auto source = std::string{
        "f: (i: int, u: unsigned) -> bool = i < u;\n"
        "g: (i: i32, s: std::size_t) -> bool = { if s >= i { return true; } return 0 <= s; }\n"
        "t: type = { n: u64 = 0; big: (this, i: i64) -> bool = n > i; }\n"
        "h: (n: int) = { (copy k: ulong = 0) while k <= n next k++ { } }\n"
        "c: (i: int, u: u32) -> bool = i < 1 < u;\n"};
    const auto result = cppfrontier::test::translate_typed(source);
    const auto messages = [&] {
        auto found = std::vector<std::string>{};
        for (const auto& diagnostic : result.diagnostics) {
            if (diagnostic.code == "mixed-sign-comparison") found.push_back(diagnostic.message);
        }
        return found;
    }();
    REQUIRE(messages.size() == 4);
    CHECK(messages[0] == "'i < u' is a mixed signed/unsigned comparison, which is unsafe - use "
                         "'as' to change the signedness of one operand, or unchecked_cmp_less "
                         "to opt out");
    CHECK(messages[1].starts_with("'s >= i' "));
    CHECK(messages[1].ends_with("unchecked_cmp_greater_eq to opt out"));
    CHECK(messages[2].starts_with("'n > i' "));
    CHECK(messages[3].starts_with("'k <= n' "));
    CHECK(result.diagnostics.size() == 4);

    auto options = cppfrontier::translation_options{};
    options.check_comparisons = false;
    const auto unchecked = cppfrontier::test::translate_typed(source, options);
    INFO(unchecked.cpp1);
    CHECK_FALSE(unchecked.has_errors());
    CHECK(unchecked.cpp1.find("return i < u;") != std::string::npos);
}

TEST_CASE("a literal's signedness is its Cpp1 type's, from its suffix and value",
          "[safety][comparisons][hunt]") {
    const auto result = cppfrontier::test::translate_typed(
        "f: (i: i64, u: u64) -> bool = {\n"
        "    _ = u < 5_n;\n"
        "    _ = i < 5_us;\n"
        "    _ = i < 5z;\n"
        "    _ = u < 5uz;\n"
        "    _ = u < 0xFF;\n"
        "    _ = i < 5ul;\n"
        "    _ = i < 0x5LLU;\n"
        "    _ = u < 1'0;\n"
        "    _ = u < 0xFFFF'FFFF;\n"
        "    _ = i < 0xFFFF'FFFF;\n"
        "    _ = i < 0o37777777777;\n"
        "    _ = i < 0b1000'0000'0000'0000'0000'0000'0000'0000;\n"
        "    _ = u < 0x1'0000'0000;\n"
        "    _ = i < 0xFFFF'FFFFl;\n"
        "    _ = i < 0xFFFF'FFFFll;\n"
        "    _ = i < 0x8000'0000z;\n"
        "    _ = i < 0x8000'0000'0000'0000;\n"
        "    return u < 0o7;\n"
        "}\n");
    auto lines = std::vector<std::uint32_t>{};
    for (const auto& diagnostic : result.diagnostics) {
        if (diagnostic.code == "mixed-sign-comparison") lines.push_back(diagnostic.span.begin.line);
    }
    CHECK(lines == std::vector<std::uint32_t>{7, 8, 11, 12, 13, 18});
    CHECK(result.diagnostics.size() == 6);
}

TEST_CASE("mixed-sign equality comparisons and is tests of known integer types are rejected",
          "[safety][comparisons][hunt]") {
    const auto result = cppfrontier::test::translate_typed(
        "positive: (v: int) -> bool = v > 0;\n"
        "f: (u: u32, i: i32) -> bool = {\n"
        "    _ = u == -1;\n"
        "    _ = u != i;\n"
        "    _ = u is (-1);\n"
        "    _ = i is 5u;\n"
        "    _ = inspect u -> int { is -1 = 1; is _ = 0; };\n"
        "    _ = u == 5u;\n"
        "    _ = u is u32;\n"
        "    _ = i is (positive);\n"
        "    _ = u < -1u;\n"
        "    return u != -0x1;\n"
        "}\n");
    auto messages = std::vector<std::pair<std::uint32_t, std::string>>{};
    for (const auto& diagnostic : result.diagnostics) {
        if (diagnostic.code == "mixed-sign-comparison") {
            messages.emplace_back(diagnostic.span.begin.line, diagnostic.message);
        }
    }
    REQUIRE(messages.size() == 6);
    CHECK(messages[0].first == 3);
    CHECK(messages[0].second == "'u == -1' is a mixed signed/unsigned comparison, which is unsafe "
                                "- use 'as' to change the signedness of one operand, or "
                                "std::cmp_equal to compare the values");
    CHECK(messages[1].first == 4);
    CHECK(messages[1].second.ends_with("std::cmp_not_equal to compare the values"));
    CHECK(messages[2].first == 5);
    CHECK(messages[2].second.starts_with("'u is (-1)' "));
    CHECK(messages[3].first == 6);
    CHECK(messages[4].first == 7);
    CHECK(messages[4].second.starts_with("'u is -1' "));
    CHECK(messages[5].first == 12);
    CHECK(result.diagnostics.size() == 6);
}

TEST_CASE("an equality of an unsigned operand and a non-negative decimal literal is accepted",
          "[safety][comparisons][hunt]") {
    const auto result = cppfrontier::test::translate_typed(
        "f: (u: u32) -> bool = {\n"
        "    _ = u == 0;\n"
        "    _ = u is (0);\n"
        "    _ = 7 != u;\n"
        "    _ = inspect u -> int { is 0 = 1; is _ = 0; };\n"
        "    _ = u > -1;\n"
        "    return u == -1;\n"
        "}\n");
    auto lines = std::vector<std::uint32_t>{};
    for (const auto& diagnostic : result.diagnostics) {
        if (diagnostic.code == "mixed-sign-comparison") lines.push_back(diagnostic.span.begin.line);
    }
    CHECK(lines == std::vector<std::uint32_t>{6, 7});
    CHECK(result.diagnostics.size() == 2);
}

TEST_CASE("a name deduced from an int or unsigned int literal has the literal's type",
          "[safety][comparisons][hunt]") {
    const auto result = cppfrontier::test::translate_typed(
        "f: (u: u32, s: std::size_t, i: i64) -> bool = {\n"
        "    m := -1;\n"
        "    n := 0;\n"
        "    h := 0xFFFF'FFFF;\n"
        "    k := 5u;\n"
        "    l := 5l;\n"
        "    w := 0x1'0000'0000;\n"
        "    _ = u == m;\n"
        "    _ = n < s;\n"
        "    _ = i == h;\n"
        "    _ = k < i;\n"
        "    _ = u < l;\n"
        "    _ = u < w;\n"
        "    _ = h == u && k == u && m < i && u == (-m);\n"
        "    return true;\n"
        "}\n");
    auto lines = std::vector<std::uint32_t>{};
    for (const auto& diagnostic : result.diagnostics) {
        if (diagnostic.code == "mixed-sign-comparison") lines.push_back(diagnostic.span.begin.line);
    }
    // `long` is 64 bits wide, and `u == (-m)` compares an unsigned with an `int`.
    CHECK(lines == std::vector<std::uint32_t>{8, 9, 10, 11, 12, 13, 14});
    CHECK(result.diagnostics.size() == 7);
}

TEST_CASE("same-sign and unknown-sign relational comparisons are left to cmp_*",
          "[safety][comparisons]") {
    const auto result = cppfrontier::translator{}.translate_source(
        "f: (i: int, j: i64, u: u8, s: std::size_t, x) -> bool = {\n"
        "    if i < j && u <= s && s > 0u && i >= -1 && 0x10u < s && x > i { return true; }\n"
        "    c: char = 'a';\n"
        "    n := 0l;\n"
        "    return c < u || n < s || unchecked_cmp_less(i, u);\n"
        "}\n");
    INFO(result.cpp1);
    REQUIRE_FALSE(result.has_errors());
    CHECK(result.cpp1.find("cpp2::impl::cmp_less(i,j) && cpp2::impl::cmp_less_eq(u,s) && "
                           "cpp2::impl::cmp_greater(s,0u) && cpp2::impl::cmp_greater_eq(i,-1) && "
                           "cpp2::impl::cmp_less(0x10u,s) && cpp2::impl::cmp_greater(x,i)") !=
          std::string::npos);
    CHECK(result.cpp1.find("cpp2::impl::cmp_less(cpp2::move(c),u) || "
                           "cpp2::impl::cmp_less(cpp2::move(n),s) || "
                           "cpp2::unchecked_cmp_less(i, u)") != std::string::npos);
}

namespace {

auto member_copy_hints(const cppfrontier::translation_result& result) -> std::vector<std::string> {
    auto messages = std::vector<std::string>{};
    for (const auto& diagnostic : result.diagnostics) {
        if (diagnostic.code == "member-copied-not-moved") {
            CHECK(diagnostic.severity == cppfrontier::diagnostic_severity::warning);
            messages.push_back(diagnostic.message);
        }
    }
    return messages;
}

auto translate_move_function(std::string_view body) -> cppfrontier::translation_result {
    return cppfrontier::translator{}.translate_source(
        "Widget: type = {\n"
        "    a: std::string = ();\n"
        "    b: std::string = ();\n"
        "    v: std::vector<std::string> = ();\n"
        "    id: int = 0;\n"
        "    operator=: (out this) = { }\n"
        "    operator=: (out this, that) = { a = that.a; b = that.b; }\n"
        "    operator=: (out this, move that) = " + std::string{body} + "\n"
        "    f: (s: std::string) -> std::string = s;\n"
        "}\n");
}

}

TEST_CASE("a member copied from a move parameter before its last use is hinted",
          "[safety][last-use][move-that]") {
    const auto result = translate_move_function("{ a = that.a; b = that.b; }");
    INFO(result.cpp1);
    CHECK_FALSE(result.has_errors());
    CHECK_FALSE(result.cpp1.empty());
    CHECK(member_copy_hints(result) == std::vector<std::string>{
        "'that.a' is copied, not moved: only the last use of 'that' moves; "
        "write '(move that.a)' to move it"});
}

TEST_CASE("member copy hints fire for whole operands that copy",
          "[safety][last-use][move-that]") {
    for (const auto* body : {"{ x := that.a; that.id = 0; }",
                             "{ x: std::string = that.a; that.id = 0; }",
                             "{ x: std::string = (); x = that.a; that.id = 0; }"}) {
        INFO(body);
        const auto result = translate_move_function(body);
        CHECK_FALSE(result.has_errors());
        CHECK(member_copy_hints(result).size() == 1);
    }
    const auto result = cppfrontier::translator{}.translate_source(
        "P: type = { public name: std::string = (); }\n"
        "f: (move p: P) -> std::string = { x := p.name; return p.name; }\n"
        "g: (move p: P) = { std::cout << p.name; x := p.name; }\n");
    CHECK_FALSE(result.has_errors());
    CHECK(member_copy_hints(result) == std::vector<std::string>{
        "'p.name' is copied, not moved: only the last use of 'p' moves; "
        "write '(move p.name)' to move it"});
}

TEST_CASE("member copy hints do not fire where a move would not help",
          "[safety][last-use][move-that]") {
    for (const auto* body : {"{ a = that.a; }",
                             "{ id = that.id; a = that.a; }",
                             "{ x := that.a.size(); y := that.v[0]; a = that.a; }",
                             "{ that.b = \"\"; a = that.a; }",
                             "{ a = (move that.a); b = (move that.b); that.id = 0; }",
                             "{ x: decltype(that.a) = (); a = that.a; }",
                             "{ std::cout << that.a; b = that.b; }",
                             "{ x := f(that.v.front()); a = that.a; }",
                             "{ a = f(that.b); }",
                             "{ x := f(that.a); that.id = 0; }"}) {
        INFO(body);
        const auto result = translate_move_function(body);
        INFO(result.cpp1);
        CHECK_FALSE(result.has_errors());
        CHECK(member_copy_hints(result).empty());
    }
}

TEST_CASE("a member copy hint knows the member types of a type named by a using-declaration",
          "[safety][last-use][hunt]") {
    const auto result = cppfrontier::translator{}.translate_source(
        "N: namespace = { T: @struct type = { n: int = 1; s: std::string = \"a\"; } }\n"
        "using N::T;\n"
        "f: (move p: T) = { x := p.n; std::cout << x << p.s; }\n"
        "g: (move p: T) = { x := p.s; std::cout << x << p.s; }\n");
    CHECK_FALSE(result.has_errors());
    CHECK(member_copy_hints(result) == std::vector<std::string>{
        "'p.s' is copied, not moved: only the last use of 'p' moves; "
        "write '(move p.s)' to move it"});
}

TEST_CASE("member copy hints do not fire for a member of an alias of a fundamental type",
          "[safety][last-use][hunt]") {
    const auto result = cppfrontier::translator{}.translate_source(
        "idx: type == int;\n"
        "T: @struct type = { n: std::size_t = 1; i: idx = 2; s: std::string = \"a\"; }\n"
        "f: (move p: T) = { x := p.n; y := p.i; z := p.s; std::cout << x << y << z << p.s; }\n");
    CHECK_FALSE(result.has_errors());
    CHECK(member_copy_hints(result) == std::vector<std::string>{
        "'p.s' is copied, not moved: only the last use of 'p' moves; "
        "write '(move p.s)' to move it"});
}

TEST_CASE("member copy hints do not fire in a loop, where a move is never safe",
          "[safety][last-use][move-that][hunt]") {
    for (const auto* body : {"{ for (1, 2) do (i) { x := that.a; } }",
                             "{ i := 0; while i < 2 next i++ { if i == 1 { x := that.a; } } }",
                             "{ do { x: std::string = that.a; } while false; }"}) {
        INFO(body);
        const auto result = translate_move_function(body);
        INFO(result.cpp1);
        CHECK_FALSE(result.has_errors());
        CHECK(member_copy_hints(result).empty());
    }
}

TEST_CASE("member copy hints are kept with -pure-cpp2",
          "[safety][last-use][move-that]") {
    auto options = cppfrontier::translation_options{};
    options.pure_cpp2 = true;
    const auto result = cppfrontier::translator{}.translate_source(
        "P: type = { public name: std::string = (); }\n"
        "f: (move p: P) = { x := p.name; y := p.name; }\n", options);
    CHECK_FALSE(result.has_errors());
    CHECK_FALSE(result.cpp1.empty());
    CHECK(member_copy_hints(result).size() == 1);
}

namespace {

// A deep copy of `input` that keeps each statement's id, as any copy of the IR does.
auto clone(const cppfrontier::statement& input) -> std::unique_ptr<cppfrontier::statement> {
    using cppfrontier::statement;
    const auto clone_list = [](const cppfrontier::statement_list& list) {
        auto result = cppfrontier::statement_list{};
        for (const auto& value : list) result.push_back(clone(*value));
        return result;
    };
    auto output = std::make_unique<statement>(input.kind);
    output->span = input.span;
    output->symbol = input.symbol;
    output->id = input.id;
    std::visit([&](const auto& form) {
        using form_type = std::remove_cvref_t<decltype(form)>;
        auto& copy = output->as<form_type>();
        if constexpr (std::is_same_v<form_type, statement::block_form>) {
            copy.parameters = form.parameters;
            copy.body = clone_list(form.body);
            for (const auto& handler : form.handlers) {
                copy.handlers.push_back({handler.caught, clone_list(handler.body)});
            }
        }
        else if constexpr (std::is_same_v<form_type, statement::if_form>) {
            copy.condition = form.condition;
            copy.body = clone_list(form.body);
            copy.else_body = clone_list(form.else_body);
            copy.has_else = form.has_else;
            copy.is_else_if = form.is_else_if;
            copy.is_constexpr = form.is_constexpr;
        }
        else if constexpr (std::is_same_v<form_type, statement::loop_form>) {
            copy.label = form.label;
            copy.condition = form.condition;
            copy.next = form.next;
            copy.range_parameter = form.range_parameter;
            copy.body = clone_list(form.body);
        }
        else if constexpr (std::is_same_v<form_type, statement::declaration_form>) {
            copy.text = form.text;
            copy.declaration = form.declaration;
        }
        else if constexpr (std::is_same_v<form_type, statement::destructuring_form>) {
            copy.bindings = form.bindings;
            copy.initializer = form.initializer;
        }
        else {
            copy = form;
        }
    }, input.form);
    return output;
}

auto clone_bodies(std::vector<cppfrontier::ir_declaration>& declarations) -> void {
    for (auto& declaration : declarations) {
        clone_bodies(declaration.members);
        if (!declaration.function_statements) continue;
        auto body = std::make_shared<cppfrontier::function_body>();
        body->span = declaration.function_statements->span;
        for (const auto& value : declaration.function_statements->statements) {
            body->statements.push_back(clone(*value));
        }
        declaration.function_statements = std::move(body);
    }
}

}

TEST_CASE("the initialization plan applies to a copy of the program",
          "[safety][last-use][deferred]") {
    const auto text = std::string{
        "f: (copy s: std::string, copy n: int) -> std::string = {\n"
        "    t: std::string;\n"
        "    t = s;\n"
        "    assert(n < 10, \"n\");\n"
        "    g := :() -> std::string = t$;\n"
        "    return g();\n"
        "}\n"
        "h: (copy x: std::string) -> std::string = x;\n"
        "point: type = {\n"
        "    name: std::string;\n"
        "    operator=: (out this, move that) = { name = that.name; }\n"
        "}\n"};
    auto result = cppfrontier::translator{}.translate_source(text);
    REQUIRE_FALSE(result.has_errors());
    const auto source = cppfrontier::source_text::from_bytes(text);
    const auto plan = cppfrontier::analyze_safety(result.program).plan;
    auto copy = result.program;
    clone_bodies(copy.declarations);
    // The copy refers to no statement of the original.
    result.program = {};
    const auto emitted = test_support::emit_cpp1(copy, source, result.tokens, result.options, plan);
    CHECK(emitted.cpp1 == result.cpp1);
    for (const auto* expected : {"t.construct(CPP2_FORWARD(s));", "cmp_less_literal(n,10)",
                                 "[_0 = cpp2::move(t.value())]", "return cpp2::move(g)();",
                                 "{ return x; }", "name{cpp2::move(that).name}"}) {
        INFO(expected);
        CHECK(emitted.cpp1.find(expected) != std::string::npos);
    }
}

TEST_CASE("pointer arithmetic on a member named through an object is diagnosed",
          "[safety][review]") {
    const auto result = cppfrontier::test::translate_typed(
        "g: int = 3;\n"
        "S: type = { public p: *int = g&; }\n"
        "main: () = { s: S = (); a := s.p + 1; _ = a; }\n");
    CHECK(std::any_of(result.diagnostics.begin(), result.diagnostics.end(),
        [](const auto& issue) {
            return issue.code == "pointer-arithmetic" && issue.span.begin.line == 3;
        }));
}

TEST_CASE("contracts evaluated on entry cannot read out parameters or named return values",
          "[safety][initializers][hunt]") {
    const auto first = [](const std::string& source) {
        const auto result = cppfrontier::translator{}.translate_source(source);
        return result.diagnostics.empty()
            ? std::string{}
            : std::to_string(result.diagnostics.front().span.begin.column) + ": " +
                result.diagnostics.front().message;
    };
    CHECK(first("f: (out x: int) pre(x > 0) = { x = 1; }\n") ==
          "21: out parameter x is used before it was initialized");
    CHECK(first("f: (out x: int) post(x$ > 0) = { x = 1; }\n") ==
          "22: out parameter x is used before it was initialized");
    CHECK(first("f: (n: int) -> (r: int) pre(r == n) = { r = n; }\n") ==
          "29: named return value r is used before it was initialized");
    CHECK(first("f: (n: int) -> (r: int) post(r$ == n) = { r = n; }\n") ==
          "30: named return value r is used before it was initialized");
    CHECK(first("f: (out x: int) pre(x > 0) = x = 1;\n") ==
          "21: out parameter x is used before it was initialized");
    // A postcondition is checked on exit, and a capture of an initialized value is not a read.
    CHECK(first("f: (out x: int) post(x > 0) = { x = 1; }\n").empty());
    CHECK(first("f: (n: int) -> (r: int = 1) post(r$ == r) = { }\n").empty());
    // The preconditions are checked before a named return value's default initializes it.
    CHECK(first("f: (n: int) -> (r: int = 1) pre(r == 1) = { }\n") ==
          "33: named return value r is used before it was initialized");
    CHECK(first("f: (out x: int) pre<unevaluated>(x > 0) = { x = 1; }\n").empty());
}

TEST_CASE("an unevaluated contract is not a read or a use", "[safety][initializers][hunt]") {
    const auto translate = [](const std::string& source) {
        return cppfrontier::translator{}.translate_source(source);
    };
    CHECK(translate("f: (out x: int) post<unevaluated>(x$ == 0) = { x = 1; }\n")
              .diagnostics.empty());
    CHECK(translate("f: () = { x: int; assert<unevaluated, x>(x > 0, \"(x)$\"); x = 1; }\n")
              .diagnostics.empty());
    const auto moved = translate(
        "g: (copy s: std::string) = { }\n"
        "f: (copy s: std::string) = { g(s); assert<unevaluated>(s.empty()); }\n"
        "h: (copy s: std::string) post<unevaluated>(s.empty()) = { g(s); }\n");
    REQUIRE(moved.diagnostics.empty());
    auto count = 0;
    for (auto at = moved.cpp1.find("g(CPP2_FORWARD(s));"); at != std::string::npos;
         at = moved.cpp1.find("g(CPP2_FORWARD(s));", at + 1)) {
        ++count;
    }
    CHECK(count == 2);
}

TEST_CASE("an expression body must initialize its out parameters before reading them",
          "[safety][initializers][hunt]") {
    const auto first = [](const std::string& source) {
        const auto result = cppfrontier::translator{}.translate_source(source);
        return result.diagnostics.empty() ? std::string{} : result.diagnostics.front().message;
    };
    CHECK(first("f: (out x: int) = std::cout << x;\n") ==
          "out parameter x is used before it was initialized");
    CHECK(first("f: (out x: int, y: int) = y + 1;\n") == "out parameter x is never initialized");
    CHECK(first("g: (out v: int) -> bool = { v = 2; return true; }\n"
                "f: (out x: int, c: bool) = c && g(out x);\n")
              .starts_with("out parameter x must be initialized on every path (an 'out' "
                           "argument"));
    CHECK(first("g: (out v: int) -> bool = { v = 2; return true; }\n"
                "f: (out x: int, c: bool) = { _ = c && g(out x); }\n")
              .starts_with("out parameter x must be initialized on every path (an 'out' "
                           "argument"));
    CHECK(first("f: (out x: int) = x = 1;\n").empty());
    CHECK(first("g: (out v: int) = v = 2;\nf: (out x: int) = g(out x);\n").empty());
}

TEST_CASE("a mixed-sign comparison is reported at its left operand",
          "[safety][comparisons][hunt]") {
    const auto columns = [](const std::string& source) {
        auto result = std::string{};
        for (const auto& issue : cppfrontier::test::translate_typed(source).diagnostics) {
            if (issue.code != "mixed-sign-comparison") continue;
            result += std::to_string(issue.span.begin.line) + ":" +
                std::to_string(issue.span.begin.column) + " ";
        }
        return result;
    };
    CHECK(columns("f: (s: std::size_t) -> bool = {\n"
                  "    return s > -1 &&\n"
                  "        s < -10;\n"
                  "}\n") == "2:12 3:9 ");
    // In an interpolation, also in a string literal there, at the operand.
    CHECK(columns("f: (s: std::size_t) = std::cout << \"(s > -1)$\";\n") == "1:38 ");
    CHECK(columns("f: (s: std::size_t) = std::cout << \"a (\\\"b (s > -1)$\\\")$\";\n") ==
          "1:45 ");
    CHECK(columns("f: (s: std::size_t) = std::cout << \"(:() -> int = 1;())$ (s > -1)$\";\n") ==
          "1:59 ");
    CHECK(columns("f: (s: std::size_t) pre(s >= -1) = { }\n") == "1:25 ");
}

TEST_CASE("a read in an interpolation is reported at its name",
          "[safety][initializers][interpolation][hunt]") {
    const auto column = [](const std::string& body) {
        const auto result = cppfrontier::translator{}.translate_source(
            "main: () = {\n    x: int;\n    " + body + "\n    x = 1;\n}\n");
        REQUIRE(result.diagnostics.size() == 1);
        CHECK(result.diagnostics.front().code == "use-before-initialization");
        return result.diagnostics.front().span.begin.column;
    };
    CHECK(column("s := \"a (x)$\";") == 14);
    CHECK(column("s := \"(1)$ (\\\"(x + 1)$\\\")$\";") == 20);
    CHECK(column("s := $R\"((1)$ (x:>3)$)\";") == 20);
    // After a function expression, which the text names.
    CHECK(column("s := \"(:() -> int = 1;())$ (x)$\";") == 33);
    CHECK(column("_ = std::max(:() -> int = 1;(), x);") == 37);
}

TEST_CASE("an uninitialized local is reported once, whichever path reports it",
          "[safety][initializers][hunt]") {
    const auto messages = [](const std::string& body) {
        auto result = std::string{};
        for (const auto& issue : cppfrontier::translator{}.translate_source(
                 "f: (n: int) -> int = { " + body + " }\n").diagnostics) {
            result += issue.message + "; ";
        }
        return result;
    };
    CHECK(messages("x: int; if n > 0 { std::cout << x; } std::cout << x; x = 1; return x;") ==
          "local variable x is used before it was initialized; ");
    CHECK(messages("x: int; while n > 0 { x = 1; } return x;") ==
          "local variable x cannot be initialized here, where the loop's next iteration would initialize it again - "
          "leave the loop after it, as by 'break', or initialize it before the loop; ");
    // A handler may be reached before or after the try block initializes it.
    CHECK(messages("x: int; try { x = 1; std::cout << x; } catch (_) { x = 2; } return x;") ==
          "local variable x cannot be initialized here, where it is initialized on some "
          "paths only; ");
    CHECK(messages("x: int; try { if n > 0 { x = 1; std::cout << x; } else { x = 3; } } "
                   "catch (_) { x = 2; } return x;") ==
          "local variable x cannot be initialized here, where it is initialized on some "
          "paths only; ");
    // A last statement that throws undoes its initializations.
    CHECK(messages("x: int; try { x = 1; } catch (_) { x = 2; } return x;").empty());
    CHECK(messages("x: int; try { std::cout << n; x = n; } catch (_) { x = 2; } return x;")
              .empty());
    CHECK(messages("x: int; try { x = 1; } catch (_) { return 0; } return x;").empty());
}

TEST_CASE("pointer arithmetic is diagnosed with the pointer as the right operand of +",
          "[safety][pointers][hunt]") {
    const auto lines = [](const std::string& source) {
        auto result = std::string{};
        for (const auto& issue : cppfrontier::test::translate_typed(source).diagnostics) {
            if (issue.code == "pointer-arithmetic") {
                result += std::to_string(issue.span.begin.line) + " ";
            }
        }
        return result;
    };
    CHECK(lines("A: namespace = { x: int = 1; p: *int = x&; }\n"
                "S: type = {\n"
                "    public q: *int = A::x&;\n"
                "    f: (this) -> *int = 1 + q;\n"
                "    g: (this, s: S) -> *int = 2 + s.q;\n"
                "}\n"
                "main: () = {\n"
                "    n := 1;\n"
                "    a := n + A::p;\n"
                "    b := 1 + A::p*;\n"
                "    c := A::p - A::p;\n"
                "    _ = a; _ = b; _ = c;\n"
                "}\n") == "4 5 9 11 ");
    CHECK(lines("f: (p: *int) -> int = 1 + g(p);\ng: (p: *int) -> int = p*;\n").empty());
    CHECK(lines("f: (p: *int) -> int = 1 + p*;\n").empty());
    // A call, a subscript or a member may be of class type, as a std::string is.
    CHECK(lines("n: () -> std::string = \"n\";\n"
                "f: (p: *const char, v: std::vector<std::string>, s: std::string) = {\n"
                "    a := n() + p;\n    b := v[0] + p;\n    c := s.substr(1) + p;\n"
                "    d := s + p;\n    e := p + s;\n    _ = a; _ = b; _ = c; _ = d; _ = e;\n}\n").empty());
}

TEST_CASE("a grouped, dereferenced or returned pointer is checked like a pointer name",
          "[safety][pointers][hunt]") {
    const auto issues = [](const std::string& source) {
        auto result = std::string{};
        for (const auto& issue : cppfrontier::test::translate_typed(source).diagnostics) {
            if (issue.code.starts_with("pointer-")) {
                result += std::to_string(issue.span.begin.line) + ":" +
                    std::to_string(issue.span.begin.column) + " ";
            }
        }
        return result;
    };
    CHECK(issues("g: int = 1;\n"
                 "f: () -> *int = g&;\n"
                 "main: () = {\n"
                 "    p: *int = g&;\n"
                 "    pp: **int = p&;\n"
                 "    a := (p) + 1;\n"
                 "    b := 1 + ((p));\n"
                 "    (p)++;\n"
                 "    c := (p)[0];\n"
                 "    (p) = nullptr;\n"
                 "    d := pp* + 1;\n"
                 "    pp*--;\n"
                 "    pp* = nullptr;\n"
                 "    e := f() + 1;\n"
                 "    _ = a; _ = b; _ = c; _ = d; _ = e;\n"
                 "}\n") ==
          "6:14 7:12 8:8 9:13 10:9 11:14 12:8 13:9 14:14 ");
    // A dereference to a non-pointer, a binary `*` and a grouped call are not pointers.
    CHECK(issues("g: int = 1;\n"
                 "h: (x: int) -> int = x;\n"
                 "main: () = {\n"
                 "    p: *int = g&;\n"
                 "    pp: **int = p&;\n"
                 "    a := (p*) + 1;\n"
                 "    b := pp** + 1;\n"
                 "    c := (pp*)* - 1;\n"
                 "    d := h((p*)) + 1;\n"
                 "    e := g * (g) + 1;\n"
                 "    _ = a; _ = b; _ = c; _ = d; _ = e;\n"
                 "}\n").empty());
    // A qualified name's dereference `N::pp*` is one operand.
    CHECK(issues("N: namespace = { g: int = 1; p: *int = g&; pp: **int = p&; }\n"
                 "main: () = {\n"
                 "    N::pp* = nullptr;\n"
                 "    a := N::pp* + 1;\n"
                 "    N::p*++;\n"
                 "    _ = a;\n"
                 "}\n") == "3:12 4:17 ");
}

TEST_CASE("a contract group is a use of the names it mentions", "[safety][contracts][hunt]") {
    auto result = cppfrontier::translator{}.translate_source(
        "main: () = {\n"
        "    g := shared.new<cpp2::contract_group>();\n"
        "    h := g;\n"
        "    assert<g*>(h.get() != nullptr);\n"
        "}\n");
    INFO(result.cpp1);
    CHECK(result.diagnostics.empty());
    CHECK(result.cpp1.find("auto h = g;") != std::string::npos);
    CHECK(result.cpp1.find("auto&& cpp2_group = (*cpp2::impl::assert_not_null(g));") !=
          std::string::npos);
    result = cppfrontier::translator{}.translate_source(
        "main: () = { g: cpp2::contract_group; assert<g>(true); g = (); }\n");
    REQUIRE(!result.diagnostics.empty());
    CHECK(result.diagnostics.front().message ==
          "local variable g is used before it was initialized");
}

TEST_CASE("a capture of an uninitialized local is reported at its capture",
          "[safety][captures]") {
    for (const auto* body : {"    f := :() -> int = 1 + x$ * x$;\n",
                             "    f := :() -> int = { y := 2; return y + x$; };\n"}) {
        CAPTURE(body);
        const auto result = cppfrontier::translator{}.translate_source(
            std::string{"main: () = {\n    x: int;\n"} + body + "    x = 1;\n    _ = f();\n}\n");
        REQUIRE(result.diagnostics.size() == 1);
        CHECK(result.diagnostics.front().message ==
              "local variable x is used before it was initialized");
        CHECK(result.diagnostics.front().span.begin.line == 3);
        CHECK(result.diagnostics.front().span.begin.column ==
              std::string_view{body}.find("x$") + 1);
    }
}

TEST_CASE("a returned copy parameter is left to Cpp1's implicit move",
          "[safety][last-use][hunt]") {
    // Where the return type is `decltype(auto)`, `cpp2::move(a)` would be a reference.
    const auto result = cppfrontier::translator{}.translate_source(
        "f: (copy a: i64) = a;\n"
        "g: (copy b: i64) -> forward _ = { return b; }\n"
        "h: (copy c: i64) = c + 1;\n"
        "k: (copy d: i64) -> i64 = { return d; }\n"
        "main: () = { std::cout << f(1) << g(2) << h(3) << k(4); }\n");
    INFO(result.cpp1);
    REQUIRE_FALSE(result.has_errors());
    CHECK(result.cpp1.find("the call\"); return a; }") != std::string::npos);
    CHECK(result.cpp1.find("the call\"); return b;") != std::string::npos);
    CHECK(result.cpp1.find("return cpp2::move(c) + 1;") != std::string::npos);
    CHECK(result.cpp1.find("return d;") != std::string::npos);
}

TEST_CASE("an out argument in a returned value initializes", "[safety][initializers][hunt]") {
    const auto messages = [](const std::string& body) {
        auto result = std::string{};
        for (const auto& issue : cppfrontier::translator{}.translate_source(
                 "set: (out a: int) -> int = { a = 1; return 1; }\n" + body).diagnostics) {
            result += issue.message + "; ";
        }
        return result;
    };
    CHECK(messages("f: () -> int = { z: int; return set(out z); }\n").empty());
    CHECK(messages("f: (out x: int) -> int = { return set(out x); }\n").empty());
    CHECK(messages("f: () -> int = { z: int; return set(out z) + set(out z); }\n") ==
          "z is passed as 'out' more than once in one expression; ");
    CHECK(messages("f: () -> int = { z: int; while true { return set(out z); } }\n").empty());
}

TEST_CASE("a null pointer value in grouping parentheses is diagnosed",
          "[safety][pointers][hunt]") {
    const auto codes = [](const std::string& source) {
        auto result = std::string{};
        for (const auto& issue : cppfrontier::test::translate_typed(source).diagnostics) {
            result += std::to_string(issue.span.begin.line) + " " + issue.code + "; ";
        }
        return result;
    };
    CHECK(codes("main: () = {\n"
                "    a := 1;\n"
                "    p: *int = (nullptr);\n"
                "    q: *int = ((0));\n"
                "    r: *int = (a&);\n"
                "    r = (nullptr);\n"
                "    r = ();\n"
                "    r = (q);\n"
                "    _ = p;\n"
                "}\n") == "3 pointer-null-initialization; 4 pointer-null-initialization; "
                          "6 pointer-null-assignment; 7 pointer-null-assignment; ");
}

TEST_CASE("a null pointer named by a contextual word is reported once",
          "[safety][pointers][hunt]") {
    const auto codes = [](const std::string& source) {
        auto result = std::string{};
        for (const auto& issue : cppfrontier::test::translate_typed(source).diagnostics) {
            result += std::to_string(issue.span.begin.line) + " " + issue.code + "; ";
        }
        return result;
    };
    CHECK(codes("node: type = {\n"
                "    next: *node = nullptr;\n"
                "}\n"
                "main: () = {\n"
                "    copy: *int = nullptr;\n"
                "    _ = copy;\n"
                "    _ = :*int = nullptr;\n"
                "}\n") == "2 pointer-null-initialization; 5 pointer-null-initialization; "
                          "7 pointer-null-initialization; ");
}

TEST_CASE("an uninitialized contract group or flag is reported at its name",
          "[safety][contracts][hunt]") {
    const auto at = [](const std::string& source) {
        auto result = std::string{};
        for (const auto& issue : cppfrontier::translator{}.translate_source(source).diagnostics) {
            result += std::to_string(issue.span.begin.line) + ":" +
                std::to_string(issue.span.begin.column) + " " + issue.code + "; ";
        }
        return result;
    };
    CHECK(at("main: () = {\n"
             "    flag: bool;\n"
             "    assert<bounds_safety, flag>(true);\n"
             "    flag = true;\n"
             "}\n") == "3:27 use-before-initialization; ");
    CHECK(at("f: (out g: cpp2::contract_group) pre<g>(true) = { g = (); }\n") ==
          "1:38 use-before-initialization; ");
}

TEST_CASE("an assignment in a next clause is an initialization inside a loop",
          "[safety][initializers][loops][hunt]") {
    for (const auto* body : {
             "x: int; i := 0; while i < 1 next x = 2 { i++; } x = 1;",
             "x: int; i := 0; do { i++; } next x = i while i < 2; x = 1;",
             "x: int; v: std::vector<int> = (); for v next x = 1 do (e) { } x = 1;",
         }) {
        const auto result = cppfrontier::translator{}.translate_source(
            std::string{"main: () = { "} + body + " }\n");
        INFO(body);
        REQUIRE(result.diagnostics.size() == 1);
        CHECK(result.diagnostics.front().message ==
              "local variable x cannot be initialized here, where the loop's next iteration would initialize it again - "
              "leave the loop after it, as by 'break', or initialize it before the loop");
    }
}

TEST_CASE("an out argument in an assignment's value initializes the local it assigns",
          "[safety][initializers][hunt]") {
    const auto messages = [](const std::string& body) {
        auto result = cppfrontier::translator{}.translate_source(
            "make: (out a: int) -> int = { a = 1; return 2; }\n" + body);
        auto text = std::string{};
        for (const auto& issue : result.diagnostics) text += issue.message + "; ";
        return std::pair{text, result.cpp1};
    };
    const auto [assigned, cpp1] = messages("f: () -> int = { x: int; x = make(out x); return x; }\n");
    CHECK(assigned.empty());
    CHECK(cpp1.find("x.value() = make(cpp2::impl::out(&x));") != std::string::npos);
    CHECK(messages("f: (c: bool) -> int = { x: int; x = c && make(out x) == 2; return x; }\n")
              .first == "local variable x cannot be initialized here, where it is initialized "
                        "on some paths only; ");
    CHECK(messages("f: () -> int = { x: int; x = make(out x) + x; return x; }\n").first ==
          "local variable x is used before it was initialized; ");
}

TEST_CASE("a named return value's default initializer reports a read at the read",
          "[safety][initializers][hunt]") {
    const auto first = [](const std::string& source) {
        const auto result = cppfrontier::translator{}.translate_source(source);
        return result.diagnostics.empty()
            ? std::string{}
            : std::to_string(result.diagnostics.front().span.begin.column) + ": " +
                result.diagnostics.front().message;
    };
    CHECK(first("f: () -> (a: int, b: int = a + 1) = { a = 3; }\n") ==
          "28: named return value a is used before it was initialized");
    CHECK(first("f: (out x: int) -> (r: int = 2 * x) = { x = 1; }\n") ==
          "34: out parameter x is used before it was initialized");
}

TEST_CASE("a call of a Cpp2 declaration named like a function that does not return may return",
          "[safety][initializers][hunt]") {
    const auto messages = [](const std::string& source) {
        auto result = std::string{};
        for (const auto& issue : cppfrontier::translator{}.translate_source(source).diagnostics) {
            result += issue.message + "; ";
        }
        return result;
    };
    const auto some_paths = std::string{
        "local variable x must be initialized on both branches or neither branch - the \"if\" "
        "on line 4 initializes it on one branch but not the other; "};
    CHECK(messages("f: (c: bool) = {\n    abort := :() = { };\n    x: int;\n"
                   "    if c { x = 1; } else { abort(); }\n    std::cout << x;\n}\n") ==
          some_paths);
    CHECK(messages("exit: (code: int) = { }\nf: (c: bool) = {\n    x: int;\n"
                   "    if c { x = 1; } else { exit(2); }\n    std::cout << x;\n}\n") ==
          some_paths);
    CHECK(messages("using std::exit;\nf: (c: bool) = {\n    x: int;\n"
                   "    if c { x = 1; } else { exit(2); }\n    std::cout << x;\n}\n").empty());
}

TEST_CASE("an if whose branches both leave, one by throw and one by return, joins nothing",
          "[safety][initializers][hunt]") {
    const auto messages = [](const std::string& body) {
        auto result = std::string{};
        for (const auto& issue : cppfrontier::translator{}.translate_source(
                 "f: (c: int) -> int = { x: int; " + body + " }\n").diagnostics) {
            result += issue.message + "; ";
        }
        return result;
    };
    CHECK(messages("if c > 0 { x = 1; } else { if c < -5 { throw(1); } else { return -1; } } "
                   "x = 2; return x;").empty());
    CHECK(messages("if c > 0 { x = 1; } else { { if c < -5 { return -2; } else { throw(2); } } } "
                   "return x;").empty());
    CHECK(messages("if c > 0 { x = 1; } else if c == 0 { return 0; } else { throw(1); } "
                   "return x;").empty());
    CHECK(messages("if c > 0 { x = 1; } else { if c < -5 { throw(1); } else { } } return x;") ==
          "local variable x must be initialized on both branches or neither branch - the \"if\" "
          "on line 1 initializes it on one branch but not the other; ");
}

TEST_CASE("a handler starts from the states in which a nested statement of its try block throws",
          "[safety][initializers][hunt]") {
    const auto messages = [](const std::string& body) {
        auto result = std::string{};
        for (const auto& issue : cppfrontier::translator{}.translate_source(
                 "may: () -> int = 1;\ng: () = { }\nf: (c: bool) -> int = { x: int; " + body +
                 " return x; }\n").diagnostics) {
            result += issue.message + "; ";
        }
        return result;
    };
    const auto some_paths = std::string{
        "local variable x cannot be initialized here, where it is initialized on some paths "
        "only; "};
    CHECK(messages("try { if c { x = may(); } else { { x = 1; } } } catch (_) { x = 2; }")
              .empty());
    CHECK(messages("try { while c { g(); break; } x = may(); } catch (_) { x = 2; }").empty());
    CHECK(messages("try { (copy y := may()) { x = y; } } catch (_) { x = 2; }").empty());
    CHECK(messages("try { try { x = may(); } catch (e: std::runtime_error) { x = 3; } } "
                   "catch (_) { x = 2; }").empty());
    CHECK(messages("try { if c { x = may(); g(); } else { x = 1; } } catch (_) { x = 2; }") ==
          some_paths);
    CHECK(messages("try { { x = may(); } g(); } catch (_) { x = 2; }") == some_paths);
    CHECK(messages("try { x = may(); while c { g(); break; } } catch (_) { x = 2; }") ==
          some_paths);
    CHECK(messages("try { try { x = may(); } catch (_) { x = 3; g(); } } catch (_) { x = 2; }") ==
          some_paths);
    CHECK(messages("try { try { x = may(); g(); } catch (e: std::runtime_error) { return 0; } } "
                   "catch (_) { x = 2; }") == some_paths);
}

TEST_CASE("an out argument in a condition initializes in the branch where it is evaluated",
          "[safety][initializers][hunt]") {
    const auto messages = [](const std::string& body) {
        auto result = std::string{};
        for (const auto& issue : cppfrontier::translator{}.translate_source(
                 "parse: (s: std::string, out v: int) -> bool = { v = 1; return true; }\n"
                 "f: (s: std::string) -> int = { y: int; " + body + " }\n").diagnostics) {
            result += issue.message + "; ";
        }
        return result;
    };
    const auto not_evaluated = std::string{
        "local variable y is used before it was initialized (an 'out' argument after '&&' or "
        "'||' or in one inspect alternative may not be evaluated, and does not initialize it); "};
    CHECK(messages("if s.empty() || !parse(s, out y) { return -1; } return y;").empty());
    CHECK(messages("if !(!s.empty() && parse(s, out y)) { return -1; } return y;").empty());
    CHECK(messages("if s.empty() || (parse(s, out y) && y > 3) { return -1; } return y;")
              .empty());
    CHECK(messages("if !s.empty() && parse(s, out y) { std::cout << y; return y; } else "
                   "{ return 0; }").empty());
    CHECK(messages("if s.empty() && parse(s, out y) { return -1; } return y;") == not_evaluated);
    CHECK(messages("if s.empty() || (parse(s, out y) || y > 3) { return -1; } return y;")
              .empty());
    CHECK(messages("if !s.empty() || parse(s, out y) { return y; } return -1;") ==
          not_evaluated);
    CHECK(messages("for (1, 2) do (e) { if s.empty() || !parse(s, out y) { continue; } } "
                   "return 0;") ==
          "local variable y cannot be initialized here, where the loop's next iteration would initialize it again - "
          "leave the loop after it, as by 'break', or initialize it before the loop; ");
}

TEST_CASE("a local of deduced type spelled with a type takes its initializer's pointer",
          "[safety][pointers][hunt]") {
    const auto lines = [](const std::string& source) {
        auto result = std::string{};
        for (const auto& issue : cppfrontier::test::translate_typed(source).diagnostics) {
            if (issue.code == "pointer-arithmetic") {
                result += std::to_string(issue.span.begin.line) + " ";
            }
        }
        return result;
    };
    CHECK(lines("main: () = {\n"
                "    x := 1;\n    p := x&;\n"
                "    a: _ = p;\n    a++;\n"
                "    b: const _ = x&;\n    _ = b + 1;\n"
                "    c: _ is std::copyable = p;\n    _ = c[0];\n"
                "    d := (p);\n    d--;\n"
                "    e: _ = (p*);\n    e++;\n"
                "}\n") == "5 7 9 11 ");
    // A parameter of deduced type has no initializer to follow.
    CHECK(lines("f: (q: _, r: _) -> _ = q + r;\ng: (q: _) = q++;\n").empty());
}

TEST_CASE("a pointer member is found through an object of a const, qualified or specialized type",
          "[safety][pointers][hunt]") {
    const auto lines = [](const std::string& source) {
        auto result = std::string{};
        for (const auto& issue : cppfrontier::test::translate_typed(source).diagnostics) {
            if (issue.code == "pointer-arithmetic") {
                result += std::to_string(issue.span.begin.line) + " ";
            }
        }
        return result;
    };
    CHECK(lines("A: namespace = {\n"
                "    S: type = { public p: *int; operator=: (out this, q: *int) = { p = q; } }\n"
                "}\n"
                "T: <U> type = { public p: *U; operator=: (out this, q: *U) = { p = q; } }\n"
                "main: () = {\n"
                "    x := 1;\n"
                "    a: A::S = (x&);\n    _ = a.p + 1;\n"
                "    b: const A::S = (x&);\n    _ = b.p[1];\n"
                "    c := :T<int> = (x&);\n    _ = c.p - 1;\n"
                "}\n") == "8 10 12 ");
    // A type of `std` is not the type of that name declared here.
    CHECK(lines("pair: <A, B> type = {\n"
                "    public first: *int;\n"
                "    operator=: (out this, q: *int) = { first = q; }\n"
                "}\n"
                "main: () = { s: std::pair<int, int> = (1, 2); _ = s.first + 1; }\n").empty());
}

TEST_CASE("a local initialized with a member or an address of any operand takes its pointer",
          "[safety][pointers][hunt]") {
    const auto lines = [](const std::string& source) {
        auto result = std::string{};
        for (const auto& issue : cppfrontier::test::translate_typed(source).diagnostics) {
            if (issue.code == "pointer-arithmetic") {
                result += std::to_string(issue.span.begin.line) + " ";
            }
        }
        return result;
    };
    CHECK(lines("S: type = {\n"
                "    public p: *int;\n"
                "    public a: std::array<int, 2> = ();\n"
                "    operator=: (out this, q: *int) = { p = q; }\n"
                "    f: (this) = {\n"
                "        b := this&;\n        b++;\n"
                "        c := this.p;\n        c++;\n"
                "        d := a[0]&;\n        d++;\n"
                "        e := this.a&;\n        e++;\n"
                "    }\n"
                "}\n"
                "g: (s: S) = {\n"
                "    h := s.p;\n    h++;\n"
                "    i := s.p*;\n    i++;\n"
                "    j := s.a.size();\n    j++;\n"
                "    k := s.a[1];\n    k++;\n"
                "}\n") == "7 9 11 13 18 ");
    CHECK(lines("N: namespace = { x: int = 0; g: *int = x&; f: () -> *int = g; }\n"
                "h: *int = N::x&;\n"
                "main: () = {\n"
                "    a := N::g;\n    a++;\n"
                "    b := ::h;\n    b++;\n"
                "    c := N::f();\n    c++;\n"
                "    d := N::x;\n    d++;\n"
                "}\n") == "5 7 9 ");
    // The address of a pointer, and a dereferenced call through a function pointer.
    CHECK(lines("g: int = 0; f: (x: int) -> *int = g&;\n"
                "main: () = {\n"
                "    x := 1;\n    p := x&;\n    pp := p&;\n"
                "    a := pp*;\n    a++;\n"
                "    fp: *(x: int) -> *int = f&;\n"
                "    b := fp(1)*;\n    b++;\n"
                "    c := fp(1);\n    c++;\n"
                "}\n") == "7 12 ");
}

TEST_CASE("a reference bound to a temporary is checked where it would dangle",
          "[safety][returns][hunt]") {
    const auto result = cppfrontier::translator{}.translate_source(
        "S: @struct type = { v: int = 5; }\n"
        "make: () -> S = S();\n"
        "value: () -> int = 1;\n"
        "H: type = {\n"
        "    m: cpp1_ref<const S> = make();\n"
        "    n: cpp1_ref<const S>;\n"
        "    operator=: (out this) = { n = make(); }\n"
        "}\n"
        "f: () -> forward const int = { r: cpp1_ref<const int> = value(); return r; }\n"
        "g: () -> int = { r: cpp1_ref<const int> = value(); return r; }\n");
    INFO(result.cpp1);
    REQUIRE_FALSE(result.has_errors());
    CHECK(result.cpp1.find("cpp2::cpp1_ref<S const > m = "
                           "cpp2::impl::braced<cpp2::cpp1_ref<S const >>(make());") !=
          std::string::npos);
    CHECK(result.cpp1.find(": n(cpp2::impl::braced<cpp2::cpp1_ref<S const >>(make()))") !=
          std::string::npos);
    // Only the reference local that a forwarding return returns is checked.
    const auto check = std::string{"static_assert(std::is_reference_v<decltype(value())>, "
                                   "\"a 'forward' return cannot return a temporary\");"};
    const auto first = result.cpp1.find(check);
    CHECK(first != std::string::npos);
    CHECK(result.cpp1.find(check, first + 1) == std::string::npos);
}

TEST_CASE("a deduced return of an unknown call of owned arguments must be a value",
          "[safety][returns][hunt]") {
    const auto result = cppfrontier::translator{}.translate_source(
        "g: (a: int, b: int) -> forward _ = std::max(a, b);\n"
        "h: (copy a: std::string, copy b: std::string) = std::max(a, b);\n"
        "k: (a: std::string, b: std::string) = std::max(a, b);\n"
        "m: (a: int) = std::max(a, 0);\n"
        "n: (x) = std::max(x, x);\n"
        "p: (x: int) = x as int;\n");
    INFO(result.cpp1);
    REQUIRE_FALSE(result.has_errors());
    const auto check = std::string{"static_assert(!std::is_reference_v<decltype(std::max("};
    CHECK(result.cpp1.find(check + "a, b))>") != std::string::npos);
    CHECK(result.cpp1.find(check + "CPP2_FORWARD(a), CPP2_FORWARD(b)))>") != std::string::npos);
    CHECK(result.cpp1.find(check + "a, 0))>") != std::string::npos);
    CHECK(result.cpp1.find("static_assert(!std::is_reference_v<decltype(cpp2::impl::as_<int>(x))>") !=
          std::string::npos);
    // `in` passes a std::string or a deduced type by reference, so `k` and `n`
    // return the caller's object.
    CHECK(std::ranges::count(result.cpp1, '!') == 4);
}

TEST_CASE("a function argument of an unknown call is no object to refer into",
          "[safety][returns][hunt]") {
    const auto result = cppfrontier::translator{}.translate_source(
        "less: (x: int, y: int) -> bool = x < y;\n"
        "g: (a: int, b: int) -> forward _ = std::max(a, b, less);\n"
        "h: (a: int, b: int) -> forward _ = std::max(a, b, :(x: int, y: int) -> bool = x < y);\n");
    INFO(result.cpp1);
    REQUIRE_FALSE(result.has_errors());
    CHECK(std::ranges::count(result.cpp1, '!') == 2);
    const auto rejected = cppfrontier::translator{}.translate_source(
        "less: (x: int, y: int) -> bool = x < y;\n"
        "k: (a: int, b: int) -> forward const int = std::max(a, b, less);\n");
    CHECK(rejected.has_errors());
    // A call of functions alone refers into no object the function owns.
    const auto functions = cppfrontier::translator{}.translate_source(
        "g: int = 5;\n"
        "getg: () -> forward int = g;\n"
        "h: () -> forward int = std::invoke(getg);\n"
        "k: () -> forward _ = std::invoke(:() -> forward int = g;);\n");
    INFO(functions.cpp1);
    REQUIRE_FALSE(functions.has_errors());
    CHECK(std::ranges::count(functions.cpp1, '!') == 0);
}

TEST_CASE("a function expression that captures is an object an unknown call may refer into",
          "[safety][returns][hunt]") {
    const auto rejected = cppfrontier::translator{}.translate_source(
        "#include <functional>\n"
        "k: () -> forward int = {\n"
        "    x: int = 5;\n"
        "    return std::invoke(:() -> forward int = x&$*;);\n"
        "}\n"
        "m: (v: int) -> forward const int = std::invoke(:() -> forward const int = v&$*;);\n");
    CHECK(std::ranges::count_if(rejected.diagnostics, [](const auto& diagnostic) {
        return diagnostic.code == "forward-return-reference";
    }) == 2);
    // A deduced one returns a value.
    const auto deduced = cppfrontier::translator{}.translate_source(
        "#include <functional>\n"
        "n: (v: int) -> forward _ = std::invoke(:() -> forward const int = v&$*;);\n");
    INFO(deduced.cpp1);
    REQUIRE_FALSE(deduced.has_errors());
    CHECK(std::ranges::count(deduced.cpp1, '!') == 1);
}

TEST_CASE("a call of a local function expression that captures nothing refers into its arguments",
          "[safety][returns][hunt]") {
    const auto accepted = cppfrontier::translator{}.translate_source(
        "g: (inout v: std::vector<int>) -> forward int = {\n"
        "    f := :(inout w: std::vector<int>) -> forward int = w[0];\n"
        "    return f(v);\n"
        "}\n"
        "h: (inout v: std::vector<int>) -> forward _ = {\n"
        "    f := :(inout w: std::vector<int>) -> forward int = w[0];\n"
        "    return f(v);\n"
        "}\n");
    INFO(accepted.cpp1);
    REQUIRE_FALSE(accepted.has_errors());
    CHECK(accepted.cpp1.find("this return refers into") == std::string::npos);
    // An argument the function owns is caught, and so is a call of one that captures.
    const auto rejected = cppfrontier::translator{}.translate_source(
        "g: () -> forward_ref _ = {\n"
        "    y: std::vector<int> = (4, 5);\n"
        "    f := :(p: *std::vector<int>) -> forward_ref _ = p*[0];\n"
        "    return f(y&);\n"
        "}\n"
        "h: (inout v: std::vector<int>) -> forward int = {\n"
        "    y: std::vector<int> = (4, 5);\n"
        "    f := :(inout w: std::vector<int>) -> forward int = y$[0];\n"
        "    return f(v);\n"
        "}\n");
    CHECK(std::ranges::count_if(rejected.diagnostics, [](const auto& diagnostic) {
        return diagnostic.code == "forward-return-reference";
    }) == 2);
}

TEST_CASE("a deduced return's reference check names what the return refers into",
          "[safety][returns][hunt]") {
    const auto result = cppfrontier::translator{}.translate_source(
        "h: (move s: std::string) = s;\n");
    CHECK(result.cpp1.find("static_assert(!std::is_reference_v<decltype(s)>, "
                           "\"this return refers into a local variable, a parameter or a "
                           "temporary, which ends with the call\");") != std::string::npos);
}

TEST_CASE("a path ends at a parenthesized no-return callee or one through a namespace alias",
          "[safety][returns][hunt]") {
    const auto result = cppfrontier::translator{}.translate_source(
        "S: namespace == std;\n"
        "abort: () = { }\n"
        "f: (k: bool) -> int = { if k { return 1; } (std::abort)(); }\n"
        "g: (k: bool) -> int = { if k { return 1; } S::exit(1); }\n"
        "h: (k: bool) -> int = { if k { return 1; } (abort)(); }\n");
    REQUIRE(result.diagnostics.size() == 1);
    CHECK(result.diagnostics.front().code == "missing-return");
    CHECK(result.diagnostics.front().span.begin.line == 5);
}

TEST_CASE("a member path through a reference member passed inout is not a last use",
          "[safety][last-use][hunt]") {
    const auto result = cppfrontier::translator{}.translate_source(
        "f_inout: (inout x: int) = { x++; }\n"
        "grow: (inout s: std::string) = { s += \"!\"; }\n"
        "A: @struct type = { c: std::add_lvalue_reference_t<int>; v: int = 0; s: std::string = \"a\"; }\n"
        "g: (move a: A) = f_inout(a.c);\n"
        "h: (move a: A) = f_inout(a.v);\n"
        "k: (move a: A) = grow(a.s);\n");
    const auto at = [&](std::uint32_t line) {
        return std::ranges::any_of(result.diagnostics, [&](const auto& issue) {
            return issue.code == "inout-last-use" && issue.span.begin.line == line;
        });
    };
    CHECK_FALSE(at(4));
    CHECK(at(5));
    CHECK(at(6));
}

TEST_CASE("a const object passed inout at its last use is left to Cpp1",
          "[safety][last-use][hunt]") {
    // The Cpp1 compiler reports that `int&` does not bind the const object.
    const auto result = cppfrontier::translator{}.translate_source(
        "f: (inout x: int) = { }\n"
        "g: () = { c: const int = 1; f(c); }\n"
        "CI: type == const int;\n"
        "k: () = { c: CI = 1; f(c); }\n"
        "A: @struct type = { v: int = 0; }\n"
        "h: (copy a: const A) = f(a.v);\n");
    CHECK(result.diagnostics.empty());
    CHECK(result.cpp1.find("f(c);") != std::string::npos);
    CHECK(result.cpp1.find("f(a.v)") != std::string::npos);
}

TEST_CASE("an argument that may convert to the constructed type is left to Cpp1",
          "[safety][last-use][hunt]") {
    // A `std::string` may convert to `T` for all the translator knows; an
    // `int` cannot.
    const auto result = cppfrontier::translator{}.translate_source(
        "T: type = { operator=: (out this, inout s: std::string) = { } }\n"
        "U: type = { operator=: (out this, inout n: int) = { } }\n"
        "f: () = { s: std::string = \"a\"; t: T = (s); }\n"
        "g: () = { n: int = 1; u: U = (n); }\n");
    REQUIRE(result.diagnostics.size() == 1);
    CHECK(result.diagnostics.front().code == "inout-last-use");
    CHECK(result.diagnostics.front().span.begin.line == 4);
}

TEST_CASE("a destructor's inout calls on this and its members are not inout-last-use",
          "[safety][last-use][hunt]") {
    // The calls are made for their effect, as a join or a flush; the object
    // is not moved there. A `move this` function other than a destructor is
    // still diagnosed.
    const auto source = [](std::string_view function) {
        return "grow: (inout v: std::vector<int>) = v.push_back(1);\n"
               "pool: type = {\n"
               "    items: std::vector<int> = ();\n"
               "    operator=: (out this) = { }\n"
               "    shutdown: (inout this) = { }\n" +
            std::string{function} + " = { shutdown(); grow(items); }\n}\n";
    };
    const auto destructor = cppfrontier::translator{}.translate_source(
        source("    operator=: (move this)"));
    CHECK(destructor.diagnostics.empty());
    CHECK(destructor.cpp1.find("    grow(items);") != std::string::npos);
    CHECK(destructor.cpp1.find("cpp2::move(*this)") == std::string::npos);
    const auto finish = cppfrontier::translator{}.translate_source(source("    finish: (move this)"));
    REQUIRE(finish.diagnostics.size() == 1);
    CHECK(finish.diagnostics.front().code == "inout-last-use");
}

TEST_CASE("an out argument passes the closure's copy or the object, and is marked", "[safety][initializers][hunt]") {
    const auto translate = [](const std::string& captured, const std::string& local) {
        return cppfrontier::translator{}.translate_source(
            "init: (out x: int) = { x = 5; }\n"
            "f: () -> int = { x := 1; y := :() = { init(" + captured + "); }; y(); init(" + local + "); return x; }\n");
    };
    const auto marked = translate("out x$", "out x");
    CHECK(marked.diagnostics.empty());
    CHECK(marked.cpp1.find("_0 = x]") != std::string::npos);
    CHECK(marked.cpp1.find("init(cpp2::impl::out(&_0));") != std::string::npos);
    CHECK(marked.cpp1.find("init(cpp2::impl::out(&x));") != std::string::npos);
    const auto unmarked = translate("x$", "x");
    REQUIRE(unmarked.diagnostics.size() == 2);
    for (const auto& found : unmarked.diagnostics) CHECK(found.code == "unmarked-out-argument");
}

TEST_CASE("a typed pack is checked as of the types it is called with", "[safety][hunt]") {
    const auto result = cppfrontier::test::translate_typed(
        "f: (xs...: unsigned) -> bool = { n: int = -1; return (... && (xs < n)); }\n"
        "main: () = { _ = f(1u, 2u); }\n");
    REQUIRE(result.diagnostics.size() == 1);
    CHECK(result.diagnostics.front().message.find("mixed signed/unsigned") != std::string::npos);
}

TEST_CASE("a string literal and a name deduced from one compare as pointers", "[safety][hunt]") {
    const auto result = cppfrontier::test::translate_typed(
        "f: () -> bool = { p := u8\"abc\"; return \"a\" == \"a\" || p == u8\"abc\"; }\n"
        "g: () -> bool = { s := \"(1)$\"; return s == \"1\"; }\n");
    REQUIRE(result.diagnostics.size() == 2);
    CHECK(result.diagnostics[0].code == "pointer-string-comparison");
    CHECK(result.diagnostics[1].code == "pointer-string-comparison");
    CHECK(result.diagnostics[1].message.find("std::u8string_view(p)") != std::string::npos);
}

TEST_CASE("a pointer tested against a parenthesized string literal compares as pointers",
          "[safety][is][hunt]") {
    const auto result = cppfrontier::test::translate_typed(
        "f: (p: *const char) -> bool = p is (\"a\") || ((p)) is ((\"b\"));\n"
        "g: (p: *const char) -> int = inspect p -> int { is (\"a\") = 1; is _ = 0; };\n"
        "h: (s: std::string, v: std::string_view) -> bool = s is (\"a\") || v is (\"b\");\n");
    REQUIRE(result.diagnostics.size() == 3);
    for (const auto& value : result.diagnostics) {
        CHECK(value.code == "pointer-string-comparison");
        CHECK(value.message.find("std::string_view(p)") != std::string::npos);
    }
    CHECK(result.diagnostics[2].span.begin.line == 2);
}

TEST_CASE("a fold over any comparison is rejected, also without comparison checks",
          "[safety][comparisons][hunt]") {
    const auto source =
        "eq: <Ts...: type> (xs...: Ts) -> bool = (xs == ...);\n"
        "ne: <Ts...: type> (xs...: Ts) -> bool = (... != xs);\n"
        "lt: <Ts...: type> (xs...: Ts) -> bool = (xs < ...);\n"
        "ok: <Ts...: type> (xs...: Ts) -> bool = (... && (xs == 1));\n";
    auto options = cppfrontier::translation_options{};
    options.check_comparisons = false;
    for (const auto& result : {cppfrontier::translator{}.translate_source(source),
                               cppfrontier::translator{}.translate_source(source, options)}) {
        auto lines = std::vector<std::uint32_t>{};
        for (const auto& diagnostic : result.diagnostics) {
            if (diagnostic.code == "comparison-fold") lines.push_back(diagnostic.span.begin.line);
        }
        CHECK(lines == std::vector<std::uint32_t>{1, 2, 3});
    }
}

TEST_CASE("a literal that fits, or that a deduced parameter takes, is accepted", "[safety][hunt]") {
    const auto result = cppfrontier::translator{}.translate_source(
        "crc: (poly: u32) -> u32 = poly;\n"
        "low: () -> u8 = { return 255; }\n"
        "least: (x: i8 = -128) -> i8 = x;\n"
        "fw: (forward x: u8) -> int = x;\n"
        "pk: (xs...: u8) -> int = (0 + ... + xs);\n"
        "main: () = {\n"
        "    _ = crc(0xEDB8'8320u) + crc(0xFFFF'FFFFu);\n"
        "    c: u32 = 0;\n"
        "    c = 0xFFFF'FFFFu;\n"
        "    v: std::vector<u8> = ();\n"
        "    v.push_back(300);\n"
        "    _ = std::max(300, 2) + low() + least() + fw(300) + pk(300, 1);\n"
        "}\n");
    CHECK(result.diagnostics.empty());
}

TEST_CASE("'this&' escaping before every member is initialized is use-before-initialization",
          "[safety][initializers]") {
    const auto codes = [](const std::string& body) {
        const auto result = cppfrontier::translator{}.translate_source(
            "peek: (s: *S) -> int = s*.b.ssize() as int;\n"
            "S: type = {\n"
            "    public a: int;\n"
            "    public p: *S;\n"
            "    public b: std::string;\n"
            "    operator=: (out this) = {\n" + body + "    }\n"
            "}\n"
            "main: () = { }\n");
        auto found = std::vector<std::string>{};
        for (const auto& diagnostic : result.diagnostics) {
            found.push_back(std::to_string(diagnostic.span.begin.line) + " " + diagnostic.code);
        }
        return found;
    };
    // Passed to a function that may read a member not yet initialized.
    for (const auto* body : {"        a = peek(this&);\n        p = this&;\n        b = \"x\";\n",
                             "        a = peek((this)&);\n        p = this&;\n        b = \"x\";\n",
                             "        a = :() -> int = peek(this&);();\n        p = this&;\n        b = \"x\";\n"}) {
        CAPTURE(body);
        CHECK(codes(body) == std::vector<std::string>{"7 use-before-initialization"});
    }
    // Stored as a member's whole value, or used after the last member.
    for (const auto* body : {"        a = 1;\n        p = this&;\n        b = \"x\";\n        a = peek(this&);\n",
                             "        a = 1;\n        p = (this)&;\n        b = \"x\";\n",
                             "        a = 1;\n        p = (this&);\n        b = \"x\";\n"}) {
        CAPTURE(body);
        CHECK(codes(body) == std::vector<std::string>{});
    }
}

TEST_CASE("pointer arithmetic is written with the runtime's opt-outs", "[safety][pointers]") {
    const auto result = cppfrontier::test::translate_typed(
        "f: (pp: **char, a: std::array<int, 3>) -> int = {\n"
        "    first := unchecked_subscript(pp, 0)&;\n"
        "    p: *const int = a.data();\n"
        "    q := unchecked_offset(p, 2);\n"
        "    _ = first;\n"
        "    return unchecked_subscript(p, 1) + unchecked_difference(q, p);\n"
        "}\n"
        "g: (p: *int) -> *int = p + 1;\n");
    INFO(result.cpp1);
    // A reference result is no view of a scalar argument of another type, as
    // `unchecked_subscript(pp, 0)`'s `char*&` is not of its index.
    CHECK(std::ranges::none_of(result.diagnostics, [](const auto& issue) { return issue.code != "pointer-arithmetic"; }));
    REQUIRE(result.diagnostics.size() == 1);
    CHECK(result.diagnostics.front().span.begin.line == 8);
    CHECK(result.diagnostics.front().message.find("opt out with 'unchecked_subscript(p, i)', "
                                                  "'unchecked_offset(p, n)', 'unchecked_difference(p, q)' or an "
                                                  "'unsafe' block") != std::string::npos);
    CHECK(result.cpp1.find("cpp2::unchecked_offset(p, 2)") != std::string::npos);
    CHECK(result.cpp1.find("cpp2::unchecked_difference(q, p)") != std::string::npos);
}
