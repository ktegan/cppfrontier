#include <catch2/catch_all.hpp>
#include <cppfrontier/translator.hpp>

#include "../support/typed_translation.hpp"

#include <string>
#include <vector>

namespace {

using cppfrontier::diagnostic;

auto lines_of(const std::vector<cppfrontier::compiled_diagnostic>& diagnostics, const std::string& code) -> std::vector<std::uint32_t> {
    auto result = std::vector<std::uint32_t>{};
    for (const auto& value : diagnostics) {
        if (value.code == code) result.push_back(value.span.begin.line);
    }
    return result;
}

}

TEST_CASE("a #pragma once is a warning in a .cpp2 file and not in a .h2 header", "[clang-diag]") {
    const auto source = std::string{"#pragma once\nsquare: (x: int) -> int = x * x;\n"};
    const auto main = cppfrontier::test::compile_phrased(source, {}, "square.cpp2");
    CHECK(main.diagnostics.empty());
    REQUIRE(main.elsewhere.size() == 1);
    CHECK(main.elsewhere.front().message == "#pragma once in main file");
    const auto header = cppfrontier::test::compile_phrased(source, {}, "square.h2");
    CHECK(header.diagnostics.empty());
    CHECK(header.elsewhere.empty());
}

TEST_CASE("a held move argument that the trait reports names the line of the holder's later use", "[clang-diag]") {
    const auto diagnostics = cppfrontier::test::compile_phrased(R"(take: (move w: std::vector<int>) = { _ = w.size(); }
main: () = {
    w: std::vector<int> = (1, 2, 3);
    p := w.data();
    take(w);
    n := 1;
    std::cout << n << p* << "\n";
}
)", {}).diagnostics;
    REQUIRE(diagnostics.size() == 1);
    CHECK(diagnostics.front().code == "move-argument-held");
    CHECK(diagnostics.front().span.begin.line == 5);
    CHECK(diagnostics.front().message ==
          "'w' is passed 'move' while 'p', which may refer to it, is used later, on line 7, so it is not moved - "
          "use 'p' before this call, or write 'copy w'");
}

TEST_CASE("a rephrased message quotes each name once, and a namespace as Clang names it", "[clang-diag]") {
    const auto diagnostics = cppfrontier::test::compile_phrased(R"(N: namespace = { a: int = 1; }
point: @struct type = { x: int; y: int; }
main: () = {
    _ = N::c;
    _ = ::zz;
    p: point = (1, 2);
    _ = p.xx;
    _ = std::strng();
}
)", {}).diagnostics;
    auto messages = std::vector<std::string>{};
    for (const auto& value : diagnostics) messages.push_back(value.message);
    CHECK(messages == std::vector<std::string>{"namespace 'N' has no member 'c'",
                                               "the global namespace has no member 'zz'",
                                               "'point' has no member 'xx'",
                                               "namespace 'std' has no member 'strng'; did you mean 'string'?"});
}

TEST_CASE("a call with the wrong number of arguments names what the function takes", "[clang-diag]") {
    const auto diagnostics = cppfrontier::test::compile_phrased(R"(void one(int x);
void most(int x, int y = 0);
void least(int x, int y, ...);
void either(int x); void either(int x, int y, int z);
template <typename T> void first(T x, int y = 0);
main: () = {
    one();
    most(1, 2, 3);
    least(1);
    either(1, 2);
    first();
}
)", {}).diagnostics;
    auto messages = std::vector<std::string>{};
    for (const auto& value : diagnostics) messages.push_back(value.message);
    CHECK(messages == std::vector<std::string>{"'one' takes 1 argument, but this call passes 0",
                                               "'most' takes at most 2 arguments, but this call passes 3",
                                               "'least' takes at least 2 arguments, but this call passes 1",
                                               "'either' takes 1 or 3 arguments, but this call passes 2",
                                               "'first' takes at least 1 argument, but this call passes 0"});
}

TEST_CASE("a constructor count mismatch is named only when no candidate takes that many arguments",
          "[clang-diag]") {
    const auto diagnostics = cppfrontier::test::compile_phrased(R"(struct two { two(int& x, int& y); };
struct one { one(int x); };
main: () = {
    a: two = (1, 2);
    b: one = (1, 2);
}
)", {}).diagnostics;
    auto messages = std::vector<std::string>{};
    for (const auto& value : diagnostics) messages.push_back(value.message);
    CHECK(messages == std::vector<std::string>{"no constructor of 'two' accepts these arguments",
                                               "'one' cannot be constructed from 2 arguments; its constructors "
                                               "take 1 argument"});
}

namespace {

// The diagnostics of a program with `prelude` before it whose holder `h`,
// declared as `declaration`, is used after the last use of `s`, with
// `experiment` enabled unless it is empty.
auto holder_diagnostics(const std::string& prelude, const std::string& declaration,
                        std::string_view experiment = {}) -> std::vector<cppfrontier::compiled_diagnostic> {
    auto options = cppfrontier::translation_options{};
    if (!experiment.empty()) REQUIRE(options.experiments.enable(experiment));
    return cppfrontier::test::compile_phrased(prelude + R"(
take: (copy s: std::string) = std::cout << s.size() << "\n";
main: () = {
    s: std::string = "a string long enough to live on the heap";
    )" + declaration + R"(
    take(s);
    std::cout << h& << "\n";
}
)", options).diagnostics;
}

auto codes(const std::vector<cppfrontier::compiled_diagnostic>& diagnostics) -> std::vector<std::string> {
    auto result = std::vector<std::string>{};
    for (const auto& value : diagnostics) result.push_back(value.code);
    return result;
}

}

TEST_CASE("a last use moved past a holder whose unknown Cpp1 class may point into it is an error",
          "[clang-diag][last-use]") {
    const auto diagnostics = holder_diagnostics("struct holder { const char* p; };", "h: holder = (s.c_str(),);");
    REQUIRE(diagnostics.size() == 1);
    CHECK(diagnostics.front().code == "unknown-holder-last-use");
    CHECK(diagnostics.front().span.begin.line == 6);
    CHECK(diagnostics.front().message ==
          "'s' is moved at its last use while 'h' is used later, on line 7, and the type of 'h', 'holder', is a "
          "Cpp1 class that may point into 's' and that 'cpp2::owns_data' does not describe, so moving 's' would "
          "leave 'h' pointing into a moved-from object - specialize 'cpp2::owns_data<holder>' as "
          "'std::false_type', which copies 's' at such last uses, or as 'std::true_type' if the class owns "
          "what it points to, or write 'copy s' to copy it at this use");
}

TEST_CASE("an unknown Cpp1 class that may point is found as a part of a holder's type", "[clang-diag][last-use]") {
    const auto wrapped = holder_diagnostics("struct holder { const char* p; };\n"
                                            "wrap: @struct type = { h: holder; }",
                                            "h: wrap = (holder(s.c_str()));");
    REQUIRE(wrapped.size() == 1);
    CHECK(wrapped.front().code == "unknown-holder-last-use");
    CHECK(wrapped.front().message.find("and 'holder', a part of the type of 'h', 'wrap', is a Cpp1 class") !=
          std::string::npos);
    const auto pair = holder_diagnostics("struct holder { const char* p; };",
                                         "h: std::pair<int, holder> = (1, holder(s.c_str()));");
    CHECK(codes(pair) == std::vector<std::string>{"unknown-holder-last-use"});
    const auto view_member = holder_diagnostics("struct holder { std::string_view v; };", "h: holder = (s,);");
    CHECK(codes(view_member) == std::vector<std::string>{"unknown-holder-last-use"});
    const auto base = holder_diagnostics("struct pointing { const char* p; };\nstruct holder : pointing {};",
                                         "h: holder = (); h.p = s.c_str();");
    CHECK(codes(base) == std::vector<std::string>{"unknown-holder-last-use"});
}

TEST_CASE("a smart pointer to a class with a virtual function is decided by the class it points to",
          "[clang-diag][last-use]") {
    const auto base = std::string{"struct base { const char* p; virtual ~base() = default; };\n"};
    const auto declaration = std::string{"h: std::unique_ptr<base> = std::make_unique<base>(); h*.p = s.c_str();"};
    const auto pointing = holder_diagnostics(base, declaration);
    REQUIRE(codes(pointing) == std::vector<std::string>{"unknown-holder-last-use"});
    CHECK(pointing.front().message.find("and 'base', a part of the type of 'h', 'std::unique_ptr<base>', is a Cpp1 "
                                        "class") != std::string::npos);
    CHECK(pointing.front().message.find("specialize 'cpp2::owns_data<base>'") != std::string::npos);
    // `cpp2::owns_data` of the class describes what a smart pointer to it owns.
    CHECK(holder_diagnostics(base + "template <> struct cpp2::owns_data<base> : std::false_type {};", declaration)
              .empty());
    CHECK(holder_diagnostics(base + "template <> struct cpp2::owns_data<base> : std::true_type {};", declaration)
              .empty());
    CHECK(holder_diagnostics("struct base { int n; virtual ~base() = default; };",
                             "h: std::unique_ptr<base> = std::make_unique<base>();")
              .empty());
}

TEST_CASE("a last use moved past a holder that owns its data, or that cpp2::owns_data describes, is no error",
          "[clang-diag][last-use]") {
    CHECK(holder_diagnostics("struct holder { int n; };", "h: holder = (unchecked_narrow<int>(s.ssize()),);").empty());
    CHECK(holder_diagnostics("struct holder { std::string text; };", "h: holder = (s,);").empty());
    CHECK(holder_diagnostics("struct holder { const char* p; };\n"
                             "template <> struct cpp2::owns_data<holder> : std::true_type {};",
                             "h: holder = (s.c_str(),);")
              .empty());
    CHECK(holder_diagnostics("struct holder { const char* p; };\n"
                             "template <> struct cpp2::owns_data<holder> : std::false_type {};",
                             "h: holder = (s.c_str(),);")
              .empty());
    // The translator knows that a view refers: the last use copies.
    CHECK(holder_diagnostics("", "h: std::string_view = s;").empty());
}

TEST_CASE("an unknown Cpp1 holder's last use is reported only where the use may move from it",
          "[clang-diag][last-use]") {
    const auto program = [](const std::string& local, const std::string& use) {
        return cppfrontier::test::compile_phrased(R"(struct holder { const char* p; };
main: () = {
    )" + local + R"(
    h: holder = (s.data(),);
    )" + use + R"(
    std::cout << h.p << "\n";
}
)", {}).diagnostics;
    };
    // `value() &&` moves the string out, through the UFCS call's lambda.
    CHECK(codes(cppfrontier::test::compile_phrased(R"(struct holder { const char* p; };
main: () = {
    s: std::optional<std::string> = ("a string long enough to live on the heap");
    h: holder = (s*.c_str(),);
    t := s.value();
    std::cout << t << h.p << "\n";
}
)", {}).diagnostics) == std::vector<std::string>{"unknown-holder-last-use"});
    const auto string = std::string{"s: std::string = \"a string long enough to live on the heap\";"};
    CHECK(codes(program(string + " v: std::vector<std::string> = ();", "v.push_back(s); _ = v;")) ==
          std::vector<std::string>{"unknown-holder-last-use"});
    // A member function that is not `&&`, and a `const&` parameter, do not move.
    CHECK(program(string, "_ = s.size();").empty());
    CHECK(program(string + " m: std::set<std::string> = ();", "_ = m.contains(s);").empty());
    // A trivially copyable object is the same after a move.
    CHECK(program("s: std::array<char, 8> = ();", "t := s; _ = t;").empty());
}

TEST_CASE("a forwarding reference parameter moves an unknown Cpp1 holder's last use where its body moves it",
          "[clang-diag][last-use]") {
    const auto program = [](const std::string& functions, const std::string& use) {
        return codes(cppfrontier::test::compile_phrased("struct holder { const char* p; };\n" + functions + R"(
main: () = {
    s: std::string = "a string long enough to live on the heap";
    h: holder = (s.data(),);
    )" + use + R"(
    std::cout << h.p << "\n";
}
)", {}).diagnostics);
    };
    const auto reported = std::vector<std::string>{"unknown-holder-last-use"};
    const auto peek = std::string{"template <typename T> void peek(T&& x) { std::cout << x.size(); }\n"};
    const auto keep = std::string{"template <typename T> void keep(T&& x) { static std::vector<std::string> all; "
                                  "all.push_back(std::forward<T>(x)); }\n"};
    CHECK(program(peek, "peek(s);").empty());
    CHECK(program(peek, "s.peek();").empty());
    CHECK(program("look: (forward x) = std::cout << x.size();", "look(s);").empty());
    CHECK(program(keep, "keep(s);") == reported);
    CHECK(program(keep, "s.keep();") == reported);
    CHECK(program("store: (forward x) = { v: std::vector<std::string> = (); v.push_back(x); }", "store(s);") ==
          reported);
    // A by-value parameter that the UFCS call's lambda passes the object to.
    CHECK(program("take: (copy t: std::string) = { _ = t.size(); }", "s.take();") == reported);
}

TEST_CASE("translation without Clang moves a last use past an unknown Cpp1 holder without an error", "[clang-diag][last-use]") {
    const auto result = cppfrontier::translator{}.translate_source(R"(struct holder { const char* p; };
take: (copy s: std::string) = std::cout << s.size() << "\n";
main: () = {
    s: std::string = "a string long enough to live on the heap";
    h: holder = (s.c_str(),);
    take(s);
    std::cout << h.p << "\n";
}
)", {});
    CHECK(result.diagnostics.empty());
    CHECK(result.cpp1.find("take(cpp2::impl::last_use_forward<decltype(s), decltype(h)>(s));") != std::string::npos);
}

TEST_CASE("a copy std::as_const(s) at a last use is unmoved with and without Clang", "[clang-diag][last-use]") {
    const auto source = std::string{R"(struct holder { const char* p; };
take: (copy s: std::string) = std::cout << s.size() << "\n";
main: () = {
    s: std::string = "a string long enough to live on the heap";
    h: holder = (s.c_str(),);
    take(std::as_const(s));
    std::cout << h.p << "\n";
}
)"};
    const auto translated = cppfrontier::translator{}.translate_source(source, {});
    CHECK(translated.diagnostics.empty());
    CHECK(translated.cpp1.find("take(std::as_const(s));") != std::string::npos);
    CHECK(cppfrontier::test::compile_phrased(source, {}).diagnostics.empty());
}

TEST_CASE("copy x is a new object, which leaves a last use and a holder alone", "[clang-diag][last-use]") {
    const auto source = std::string{R"(struct holder { const char* p; };
take: (copy s: std::string) = std::cout << s.size() << "\n";
main: () = {
    s: std::string = "a string long enough to live on the heap";
    h: holder = (s.c_str(),);
    take(copy s);
    t := (copy s);
    std::cout << h.p << t << "\n";
}
)"};
    const auto translated = cppfrontier::translator{}.translate_source(source, {});
    CHECK(translated.diagnostics.empty());
    CHECK(translated.cpp1.find("take(CPP2_COPY(s));") != std::string::npos);
    CHECK(cppfrontier::test::compile_phrased(source, {}).diagnostics.empty());
}

TEST_CASE("owning-last-use copies at a last use that an unknown Cpp1 holder may refer to, which is no error",
          "[clang-diag][last-use][experiments]") {
    CHECK(holder_diagnostics("struct holder { const char* p; };", "h: holder = (s.c_str(),);", "owning-last-use")
              .empty());
}

TEST_CASE("a holder made from a holder of an unknown Cpp1 class that may point is named with it",
          "[clang-diag][last-use]") {
    const auto diagnostics = cppfrontier::test::compile_phrased(R"(struct holder { const char* p; };
take: (copy s: std::string) = std::cout << s.size() << "\n";
main: () = {
    s: std::string = "a string long enough to live on the heap";
    h: holder = (s.c_str(),);
    o: std::optional<holder> = (h);
    take(s);
    std::cout << o*.p << "\n";
}
)", {}).diagnostics;
    REQUIRE(diagnostics.size() == 1);
    CHECK(diagnostics.front().code == "unknown-holder-last-use");
    CHECK(diagnostics.front().message.starts_with(
        "'s' is moved at its last use while 'o', made from 'h', is used later, on line 8, and the type of 'h', "
        "'holder', is a Cpp1 class"));
    // One holder that owns its data otherwise lets the last use move.
    const auto owned = cppfrontier::test::compile_phrased(R"(struct holder { const char* p; };
take: (copy s: std::string) = std::cout << s.size() << "\n";
main: () = {
    s: std::string = "a string long enough to live on the heap";
    h: holder = (s.c_str(),);
    o: std::string = (h.p);
    take(s);
    std::cout << o << "\n";
}
)", {}).diagnostics;
    CHECK(owned.empty());
}

TEST_CASE("each failing 'as' of one type pair is reported at its own line", "[clang-diag]") {
    const auto diagnostics = cppfrontier::test::compile_phrased(R"(main: () = {
    s: std::string = "a";
    _ = s as int;
    _ = s as int;
    f := :() = { _ = s$ as int; _ = s$ as int; };
    f();
    std::cout << s;
}
)", {}).diagnostics;
    CHECK(lines_of(diagnostics, "as-no-conversion") == std::vector<std::uint32_t>{3, 4, 5, 5});
}

TEST_CASE("Clang's warnings of undefined behavior are undefined-behavior warnings on Cpp2 lines",
          "[clang-diag]") {
    const auto compiled = cppfrontier::test::compile_phrased(R"(int cpp1(int x) { return x << 40; }
no_value: (x: int) -> std::string = { std::cout << x; }
shifted: (x: int) -> int = x << 40;
in_range: (x: int) -> int = x << 31;
main: () -> int = cpp1(1) + no_value(1).ssize() + shifted(1) + in_range(1);
)", {});
    CHECK(lines_of(compiled.diagnostics, "undefined-behavior") == std::vector<std::uint32_t>{2, 3});
    REQUIRE(lines_of(compiled.diagnostics, "compiler-warning") == std::vector<std::uint32_t>{1});
    for (const auto& value : compiled.diagnostics) {
        CAPTURE(value.code, value.message);
        CHECK(value.severity == cppfrontier::diagnostic_severity::warning);
    }
}

TEST_CASE("a generated defaulted member and a void return written as an alias give no warning", "[clang-diag]") {
    const auto compiled = cppfrontier::test::compile_phrased(R"(B: type = { v: int; operator=: (out this, x: int) = { v = x; } }
t: type = { this: B; using B::operator=; }
g: <T: type> () -> std::void_t<T> = { }
v: @value type = { p: std::unique_ptr<int> = (); }
main: () = { _ = :t = (1); g<int>(); }
)", {});
    for (const auto& value : compiled.diagnostics) UNSCOPED_INFO(value.message);
    CHECK(compiled.diagnostics.empty());
    const auto cpp1 = cppfrontier::test::compile_phrased(
        "struct A { A(A const&) = default; std::unique_ptr<int> p; };\nmain: () = { }\n", {});
    CHECK(cpp1.diagnostics.size() + cpp1.elsewhere.size() == 1);
}
