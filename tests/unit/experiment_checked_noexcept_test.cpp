#include <catch2/catch_all.hpp>
#include <cppfrontier/translator.hpp>
#include "../support/typed_translation.hpp"

#include <string>
#include <vector>

namespace {

auto options(bool enabled = true) -> cppfrontier::translation_options {
    auto result = cppfrontier::translation_options{};
    if (enabled) REQUIRE(result.experiments.enable("checked-noexcept"));
    return result;
}

// Where the errors in `source` are, each as `line:column code`.
auto errors(const std::string& source, const std::string& path = "typed.cpp2") -> std::vector<std::string> {
    auto found = std::vector<std::string>{};
    for (const auto& issue : cppfrontier::test::compile_phrased(source, options(), path).diagnostics) {
        INFO(issue.message);
        found.push_back(std::to_string(issue.span.begin.line) + ":" + std::to_string(issue.span.begin.column) + " " +
                        issue.code);
    }
    return found;
}

using list = std::vector<std::string>;

}

TEST_CASE("a function declared noexcept is noexcept", "[experiments][checked-noexcept]") {
    const auto result = cppfrontier::translator{}.translate_source(
        "f: (x: int) noexcept -> int = x;\n"
        "t: type = {\n"
        "    operator=: (out this) noexcept = { }\n"
        "    operator=: (out this, x: int) noexcept = { }\n"
        "    operator=: (out this, that) = { }\n"
        "    g: (this) noexcept = { }\n"
        "    h: (virtual this) noexcept -> int = 1;\n"
        "    operator++: (inout this) noexcept -> forward t = { return this; }\n"
        "}\n"
        "p: *(x: int) noexcept -> int = f&;\n"
        "main: () = { i := 1; _ = :(copy x: int) noexcept -> int = { x += i$; return x; }; }\n",
        options());
    INFO(result.cpp1);
    REQUIRE_FALSE(result.has_errors());
    const auto has = [&](std::string_view text) { return result.cpp1.find(text) != std::string::npos; };
    CHECK(has("auto f(cpp2::impl::in<int> x) noexcept -> int;"));
    CHECK(has("t() noexcept"));
    CHECK(has("explicit t(cpp2::impl::in<int> x) noexcept"));
    CHECK(has("auto g() const& noexcept -> void"));
    CHECK(has("virtual auto h() const noexcept -> int"));
    CHECK(has("auto operator++()& noexcept -> t&"));
    CHECK(has("int unnamed_param_2)& -> t {"));
    CHECK(has("int(*p)(cpp2::impl::in<int> x) noexcept"));
    CHECK(has("(int x) noexcept -> int"));
}

TEST_CASE("each expression that may throw is an error of its own", "[experiments][checked-noexcept]") {
    CHECK(errors("g: (x: int) -> int = x;\nf: () noexcept = { _ = g(g(1)) + g(2); }\n") ==
          list{"2:24 noexcept-throws", "2:26 noexcept-throws", "2:34 noexcept-throws"});
    CHECK(errors("f: () noexcept = { throw(1); }\n") == list{"1:20 noexcept-throws"});
    CHECK(errors("g: () = { }\nf: () noexcept = { h := :() = { g(); }; _ = h; }\n").empty());
}

TEST_CASE("the runtime's checks and a contract's report do not throw", "[experiments][checked-noexcept]") {
    CHECK(errors("group: type = {\n"
                 "    is_active: (this) -> bool = true;\n"
                 "    report_violation: (this, msg: *const char) = { _ = msg; }\n"
                 "}\n"
                 "g: group = ();\n"
                 "f: (v: std::vector<int>, i: int, p: *int) noexcept -> int\n"
                 "    pre<g>(i > 0, \"m\" + std::to_string(i))\n"
                 "    post<g>(i > 1)\n"
                 "= { assert(i > 2); return v[i] / p* + v[0]; }\n"
                 "h: (x: int) noexcept -> int == { assert(x > 0); return x; }\n").empty());
    CHECK(errors("g: () -> bool = true;\n"
                 "f: () noexcept pre(g()) post(g()) = { }\n") ==
          list{"2:20 noexcept-throws", "2:30 noexcept-throws"});
    CHECK(errors("f: (x: int) noexcept -> std::string = \"(x)$ and (x + 1)$\";\n") == list{"1:39 noexcept-throws"});
    CHECK(errors("g: () = { }\n"
                 "f: (x: bool) noexcept = { if x { g(); cpp2::type_safety.report_violation(\"\"); } }\n") ==
          list{"2:34 noexcept-throws"});
    CHECK(errors("f: (v: std::vector<cpp2::contract_group>) noexcept = { assert<v.at(0)>(true); }\n") ==
          list{"1:65 noexcept-throws"});
}

TEST_CASE("only a handler of everything handles what a call throws", "[experiments][checked-noexcept]") {
    const auto g = std::string{"g: () = { }\n"};
    CHECK(errors(g + "f: () noexcept = { try { g(); } catch (_) { } }\n").empty());
    CHECK(errors(g + "f: () noexcept = { try { g(); } catch (_: int) { } }\n") == list{"2:26 noexcept-throws"});
    CHECK(errors(g + "f: () noexcept = { try { g(); } catch (_) { throw; } }\n") == list{"2:45 noexcept-throws"});
}

TEST_CASE("a template is checked in each instantiation", "[experiments][checked-noexcept]") {
    const auto text = std::string{"f: <T> (x: T) noexcept -> T = x;\n"};
    CHECK(errors(text + "main: () = { _ = f(1); }\n").empty());
    CHECK(errors(text + "main: () = { _ = f(1); _ = f(std::string(\"a\")); }\n") == list{"1:31 noexcept-throws"});
    CHECK(errors("g: (x: int) -> int = x;\nmain: () = { f := :(x) noexcept = { _ = g(x); }; f(1); }\n") ==
          list{"2:41 noexcept-throws"});
}

TEST_CASE("a constructor's initializers are part of its body", "[experiments][checked-noexcept]") {
    CHECK(errors("t: type = {\n"
                 "    a: std::string = \"a\";\n"
                 "    b: std::string;\n"
                 "    operator=: (out this, s: std::string) noexcept = {\n"
                 "        b = s;\n"
                 "    }\n"
                 "}\n").size() == 2);
}

TEST_CASE("a header's functions declared noexcept are checked", "[experiments][checked-noexcept]") {
    CHECK(errors("g: () = { }\nf: () noexcept = { g(); }\n", "typed.h2") == list{"2:20 noexcept-throws"});
}

TEST_CASE("an override of a noexcept function is noexcept", "[experiments][checked-noexcept]") {
    const auto type = [](const std::string& specifier) {
        return "e: type = { this: std::exception = (); operator=: (out this) = { }\n"
               "what: (override this) " + specifier + "-> *const char = \"e\"; }\n";
    };
    CHECK(errors(type("noexcept ")).empty());
    CHECK(errors(type("")) == list{"2:1 override-noexcept"});
}

TEST_CASE("noexcept names its experiment", "[experiments][checked-noexcept]") {
    const auto codes = [](const std::string& source, bool enabled) {
        auto found = list{};
        for (const auto& issue : cppfrontier::translator{}.translate_source(source, options(enabled)).diagnostics) {
            found.push_back(issue.code);
        }
        return found;
    };
    CHECK(codes("f: () noexcept -> int = 1;\n", false) == list{"experiment-form"});
    CHECK(codes("p: *() noexcept -> int = nullptr;\n", false) == list{"experiment-form"});
    CHECK(codes("f: () noexcept(true) = { }\n", true) == list{"noexcept-condition"});
    CHECK(codes("f: () throws noexcept = { }\n", true) == list{"signature-order"});
    CHECK(codes("x: int noexcept = 1;\n", true) == list{"signature-on-object"});
}
