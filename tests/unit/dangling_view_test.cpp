#include <catch2/catch_all.hpp>
#include <cppfrontier/translator.hpp>

#include "../support/typed_translation.hpp"

#include <cstdint>
#include <string>
#include <vector>

// The temporaries that a borrow outlives (`dangling-view`), as the
// invalidated-view check reports them.

namespace {

// The reports of `source`, each its line, column and message.
struct report final {
    std::uint32_t line = 0;
    std::uint32_t column = 0;
    std::string message;
};

auto reports(const std::string& source, bool invalidated = true) -> std::vector<report> {
    auto options = cppfrontier::translation_options{};
    options.check_invalidated_view = invalidated;
    auto found = std::vector<report>{};
    for (const auto& issue : cppfrontier::test::translate_typed(source, options).diagnostics) {
        INFO(issue.code << ": " << issue.message);
        CHECK(issue.code == "dangling-view");
        found.push_back({issue.span.begin.line, issue.span.begin.column, issue.message});
    }
    return found;
}

}

TEST_CASE("a view from a lifetimebound parameter's temporary argument dangles once stored", "[dangling-view]") {
    const auto found = reports(R"(auto bound(const std::string& s [[clang::lifetimebound]]) -> std::string_view;
[[cpp2::result("none")]] auto unbound(const std::string& s) -> std::string_view;

mk: () -> std::string = "a";
f: () = { w: std::string_view = bound(mk()); _ = w; }
g: () = { w: std::string_view = unbound(mk()); _ = w; }
)");
    REQUIRE(found.size() == 1);
    CHECK(found[0].line == 5);
    CHECK(found[0].column == 39);
    CHECK(found[0].message.starts_with("this expression makes a temporary std::string, which this view"));
}

TEST_CASE("a temporary is reported in each instantiation that makes one that a view refers into", "[dangling-view]") {
    const auto found = reports(R"(first: (s: std::string) -> std::string_view = s;
first: (s: std::string_view) -> std::string_view = s;
f: <T> () = { w: std::string_view = first(T("x")); _ = w; }
main: () = { f<std::string>(); f<std::string_view>(); }
)");
    REQUIRE(found.size() == 1);
    CHECK(found[0].line == 3);
    CHECK(found[0].message.ends_with("(in `f<std::string>`)"));
}

TEST_CASE("a Cpp2 callee's forward result refers into the argument it returns a part of", "[dangling-view]") {
    const auto found = reports(R"(mkv: () -> std::vector<int> = (1, 2);
first: (v: std::vector<int>) -> forward const int = v[0];
f: () = { r: * const int = first(mkv())&; _ = r; }
g: () = { v := mkv(); r: * const int = first(v)&; _ = r; }
)");
    REQUIRE(found.size() == 1);
    CHECK(found[0].line == 3);
    CHECK(found[0].column == 34);
    CHECK(found[0].message.starts_with("this expression makes a temporary std::vector<int>"));
}

TEST_CASE("a Cpp2 member function's result refers into its temporary object as its body does", "[dangling-view]") {
    const auto found = reports(R"(holder: type = {
    s: std::string = "a";
    operator=: (out this) = { }
    data: (this) -> std::string_view = s;
    data: (this, t: std::string_view) -> std::string_view = t;
}
f: () = { w: std::string_view = holder().data(); _ = w; }
g: () = { w: std::string_view = holder().data("x"); _ = w; }
)");
    REQUIRE(found.size() == 1);
    CHECK(found[0].line == 7);
    CHECK(found[0].column == 33);
    CHECK(found[0].message.starts_with("this expression makes a temporary holder"));
}

TEST_CASE("the initializer of an object outside functions makes temporaries too", "[dangling-view]") {
    const auto found = reports(R"(mk: () -> std::string = "a";
w: std::string_view = mk();
s: std::string = mk();
holder: @struct type = {
    v: std::string_view = mk();
}
)");
    REQUIRE(found.size() == 2);
    CHECK(found[0].line == 2);
    CHECK(found[1].line == 5);
}

TEST_CASE("temporaries are reported without the invalidated-view check, changes are not", "[dangling-view]") {
    const auto found = reports(R"(mk: () -> std::string = "a";
f: () = {
    s := mk();
    v: std::string_view = s;
    s = s + s;
    std::cout << v;
    w: std::string_view = mk();
    std::cout << w;
}
)", false);
    REQUIRE(found.size() == 1);
    CHECK(found[0].line == 7);
}
