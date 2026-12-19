#include <catch2/catch_all.hpp>
#include <cppfrontier/translator.hpp>

#include "../../src/borrow_rules.hpp"
#include "../support/typed_translation.hpp"

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

namespace {

// The translation of `source` with the typed checks run, under
// `invalidated-view` and `also`.
auto translate(const std::string& source, std::initializer_list<std::string_view> also = {},
               std::vector<std::string> rules = {}) -> cppfrontier::translation_result {
    auto options = cppfrontier::translation_options{};
    REQUIRE(options.experiments.enable("invalidated-view"));
    for (const auto other : also) REQUIRE(options.experiments.enable(other));
    options.borrow_rules = std::move(rules);
    return cppfrontier::test::translate_typed(source, options);
}

auto has(const cppfrontier::translation_result& result, std::string_view code, std::uint32_t line) -> bool {
    return std::ranges::any_of(result.diagnostics, [&](const auto& issue) {
        return issue.code == code && issue.span.begin.line == line;
    });
}

// The check's diagnostics, one per element.
auto views(const cppfrontier::translation_result& result) -> std::vector<std::string> {
    auto found = std::vector<std::string>{};
    for (const auto& issue : result.diagnostics) {
        if (issue.code.ends_with("invalidated-view") || issue.code == "range-invalidated") {
            found.push_back(issue.code + " " + std::to_string(issue.span.begin.line) + ": " + issue.message);
        }
    }
    return found;
}

}

TEST_CASE("a pointer into a vector's element is invalidated by push_back", "[experiments][invalidated-view]") {
    const auto result = translate(R"(main: () = {
    v: std::vector<int> = (1, 2, 3);
    p := v[0]&;
    v.push_back(4);
    std::cout << p*;
}
)");
    INFO(Catch::rangeToString(views(result)));
    CHECK(has(result, "invalidated-view", 5));
}

TEST_CASE("a string view is invalidated by assigning its string", "[experiments][invalidated-view]") {
    const auto result = translate(R"(main: () = {
    s: std::string = "a string long enough to live on the heap";
    sv: std::string_view = s;
    s = "other";
    std::cout << sv;
}
)");
    INFO(Catch::rangeToString(views(result)));
    CHECK(has(result, "invalidated-view", 5));
}

TEST_CASE("a Cpp2 function that grows its inout vector invalidates an iterator", "[experiments][invalidated-view]") {
    const auto result = translate(R"(grow: (inout v: std::vector<int>) = { v.push_back(1); }
look: (inout v: std::vector<int>) = { std::cout << v.size(); }
main: () = {
    v: std::vector<int> = (1, 2, 3);
    it := v.begin();
    look(v);
    std::cout << it*;
    grow(v);
    std::cout << it*;
}
)");
    INFO(Catch::rangeToString(views(result)));
    CHECK_FALSE(has(result, "invalidated-view", 7));
    CHECK(has(result, "invalidated-view", 9));
}

TEST_CASE("changing the range of a for loop is range-invalidated", "[experiments][invalidated-view]") {
    const auto result = translate(R"(main: () = {
    v: std::vector<int> = (1, 2, 3);
    for v do (e) {
        v.push_back(e);
    }
    for v do (e) {
        v[0] = e;
    }
}
)");
    INFO(Catch::rangeToString(views(result)));
    CHECK(has(result, "range-invalidated", 4));
    CHECK(views(result).size() == 1);
}

TEST_CASE("element assignment and erase loops keep borrows valid", "[experiments][invalidated-view]") {
    const auto result = translate(R"(main: () = {
    v: std::vector<int> = (1, 2, 3);
    p := v[0]&;
    i := 1;
    v[i] = 5;
    std::cout << p*;
    it := v.begin();
    while it != v.end() {
        if it* == 2 { it = v.erase(it); }
        else { it++; }
    }
    s: std::vector<std::string> = ("a", "b");
    q := s[0]&;
    s[1] = "c";
    std::cout << q*;
}
)");
    INFO(Catch::rangeToString(views(result)));
    CHECK(views(result).empty());
}

TEST_CASE("a borrow invalidated on one path is maybe-invalidated-view", "[experiments][invalidated-view]") {
    const auto result = translate(R"(main: (args) = {
    v: std::vector<int> = (1, 2, 3);
    p := v[0]&;
    if args.ssize() > 1 { v.clear(); }
    std::cout << p*;
}
)");
    INFO(Catch::rangeToString(views(result)));
    CHECK(has(result, "maybe-invalidated-view", 5));
}

TEST_CASE("a borrow of a local whose scope ended is invalidated-view", "[experiments][invalidated-view]") {
    const auto result = translate(R"(main: () = {
    p: * int;
    {
        x := 5;
        p = x&;
    }
    std::cout << p*;
}
)");
    INFO(Catch::rangeToString(views(result)));
    CHECK(has(result, "invalidated-view", 7));
}

TEST_CASE("an invalidation in a loop reaches the next iteration", "[experiments][invalidated-view]") {
    const auto result = translate(R"(main: (args) = {
    v: std::vector<int> = (1, 2, 3);
    it := v.begin();
    i := 0;
    while i < args.ssize() next i++ {
        std::cout << it*;
        v.push_back(i);
    }
}
)");
    INFO(Catch::rangeToString(views(result)));
    CHECK(has(result, "maybe-invalidated-view", 6));
}

TEST_CASE("a Cpp2 member function is summarized from its body", "[experiments][invalidated-view]") {
    const auto result = translate(R"(holder: type = {
    items: std::vector<int> = ();
    add: (inout this, x: int) = { items.push_back(x); }
    first: (in this) -> forward int = items[0];
    touch: (inout this) = { _ = items.ssize(); }
}
main: () = {
    h: holder = ();
    h.add(1);
    r := h.first()&;
    h.touch();
    std::cout << r*;
    h.add(2);
    std::cout << r*;
}
)");
    INFO(Catch::rangeToString(views(result)));
    CHECK_FALSE(has(result, "invalidated-view", 12));
    CHECK(has(result, "invalidated-view", 14));
}

TEST_CASE("forward arguments and explicit moves", "[experiments][invalidated-view]") {
    const auto result = translate(R"(look: (forward x: std::vector<int>) = { std::cout << x.size(); }
take: (move v: std::vector<int>) = { std::cout << v.size(); }
main: () = {
    v: std::vector<int> = (1, 2);
    p := v[0]&;
    look(v);
    std::cout << p*;
    take(move v);
    std::cout << p*;
}
)");
    INFO(Catch::rangeToString(views(result)));
    CHECK_FALSE(has(result, "invalidated-view", 7));
    CHECK(has(result, "invalidated-view", 9));
}

TEST_CASE("invalidation-guarantees keeps what node containers guarantee", "[experiments][invalidated-view]") {
    const auto source = std::string{R"(main: () = {
    l: std::list<int> = (1, 2, 3);
    it := l.begin();
    l.push_back(4);
    std::cout << it*;
    m: std::map<int, int> = ();
    m[1] = 2;
    r := m[1]&;
    m[2] = 3;
    std::cout << r*;
    u: std::unordered_map<int, int> = ();
    u[1] = 2;
    a := u[1]&;
    b := u.begin();
    u[3] = 4;
    std::cout << a*;
    std::cout << b*.second;
}
)"};
    const auto without = translate(source);
    INFO(Catch::rangeToString(views(without)));
    CHECK(has(without, "invalidated-view", 5));
    CHECK(has(without, "invalidated-view", 10));
    CHECK(has(without, "invalidated-view", 16));
    const auto with = translate(source, {"invalidation-guarantees"});
    INFO(Catch::rangeToString(views(with)));
    CHECK(views(with).size() == 1);
    CHECK(has(with, "invalidated-view", 17));
}

namespace {

constexpr auto cpp1_classes = R"(#include "cpp2borrow.h"
struct my_vec {
    int* data = new int[16]{};
    int count = 0;
    ~my_vec() { delete[] data; }
    int* begin() { return data; }
    int* end() { return data + count; }
    void push(int x) { data[count++] = x; }
    CPP2_LIFETIME_CONST void set(int i, int x) { data[i] = x; }
    [[cpp2::invalidates]] void shrink() const {}
};
main: () = {
    v: my_vec = ();
    v.push(1);
    p := v.begin();
    v.set(0, 2);
    std::cout << p*;
    v.push(2);
    std::cout << p*;
    q := v.begin();
    v.shrink();
    std::cout << q*;
}
)";

}

TEST_CASE("a Cpp1 class's shape and attributes say what it invalidates", "[experiments][invalidated-view]") {
    const auto result = translate(cpp1_classes);
    INFO(Catch::rangeToString(views(result)));
    CHECK_FALSE(has(result, "invalidated-view", 17));
    CHECK(has(result, "invalidated-view", 19));
    CHECK(has(result, "invalidated-view", 22));
}

TEST_CASE("a user's borrow rules attach attributes", "[experiments][invalidated-view]") {
    const auto path = std::filesystem::temp_directory_path() / "cppfrontier-invalidated-view-test.rules";
    {
        auto file = std::ofstream{path};
        file << "# kept\nmy_vec::push gsl::lifetime_const\n";
    }
    const auto result = translate(cpp1_classes, {}, {path.string()});
    std::filesystem::remove(path);
    INFO(Catch::rangeToString(views(result)));
    CHECK_FALSE(has(result, "invalidated-view", 19));
    CHECK(has(result, "invalidated-view", 22));
}

TEST_CASE("borrow rules files parse attributes onto declarations", "[experiments][invalidated-view]") {
    auto rules = cppfrontier::borrow_rules{};
    CHECK_FALSE(cppfrontier::parse_borrow_rules(R"(# a comment
std::list::insert   gsl::lifetime_const
std::unordered_map::insert [[cpp2::lifetime_const("addresses")]]
std::min([[clang::lifetimebound]] _, [[clang::lifetimebound]] const T &)
lib::view           gsl::Pointer(int)
lib::release        cpp2::result("none") cpp2::invalidates
)", "a.rules", rules));
    const auto* insert = rules.find("std::list::insert");
    REQUIRE(insert != nullptr);
    CHECK(insert->marks.effect == cppfrontier::borrow_effect::lifetime_const);
    CHECK(rules.find("std::unordered_map::insert")->marks.effect == cppfrontier::borrow_effect::keeps_addresses);
    const auto* min = rules.find("std::min", {"const int &", "const T&"});
    REQUIRE(min != nullptr);
    CHECK(min->marks.bound == std::vector<std::size_t>{0, 1});
    CHECK(rules.find("std::min", {"int", "int", "int"}) == nullptr);
    CHECK(rules.find("lib::view")->marks.kind == cppfrontier::borrow_kind::pointer);
    CHECK(rules.find("lib::release")->marks.result == cppfrontier::borrow_result::nothing);
    // A later rule for the same declaration replaces the earlier.
    CHECK_FALSE(cppfrontier::parse_borrow_rules("std::list::insert cpp2::invalidates\n", "b.rules", rules));
    CHECK(rules.find("std::list::insert")->marks.effect == cppfrontier::borrow_effect::invalidates);
    const auto error = cppfrontier::parse_borrow_rules("\nx::y cpp2::result(\"elsewhere\")\n", "c.rules", rules);
    REQUIRE(error);
    CHECK(error->starts_with("c.rules:2: "));
    CHECK(cppfrontier::parse_borrow_rules("x::y gsl::Unknown\n", "d.rules", rules));
    CHECK(cppfrontier::rule_name("std::__cxx11::list<int, std::allocator<int>>::insert") == "std::list::insert");
}

TEST_CASE("smart and weak pointers and borrows reached through a pointer stay valid", "[experiments][invalidated-view]") {
    const auto result = translate(R"(node: type = {
    public next: std::unique_ptr<node> = ();
    operator=: (out this) = { }
}
take: (move p: std::unique_ptr<int>) = { std::cout << p*; }
keep: <Args...> (inout v: std::vector<int>, forward args...: Args) -> * int = {
    p := std::make_unique<int>(1);
    raw := p.get();
    take(move p);
    v.push_back((args + ...));
    return raw;
}
main: () = {
    p := std::make_unique<int>(1);
    raw := p.get();
    take(move p);
    s := std::make_shared<int>(2);
    w: std::weak_ptr<int> = s;
    s.reset();
    std::cout << w.expired();
    head: std::unique_ptr<node> = ();
    slot: *std::unique_ptr<node> = head&;
    while slot*.get() != nullptr { slot = slot*.get()*.next&; }
    slot* = std::make_unique<node>();
    std::cout << (slot*.get() != nullptr);
    v: std::vector<int> = (1);
    q := keep(v, 1, 2);
    _ = raw;
    std::cout << q*;
}
)");
    INFO(Catch::rangeToString(views(result)));
    CHECK(views(result).empty());
}

TEST_CASE("nested subscripts and member paths borrow their own parts", "[experiments][invalidated-view]") {
    const auto result = translate(R"(pair_of: @struct type = {
    public a: std::vector<int> = (1);
    public b: std::vector<int> = (2);
}
main: () = {
    grid: std::vector<std::vector<int>> = ((1, 2), (3, 4));
    g := grid[1][0]&;
    grid[1][1] = 5;
    std::cout << g*;
    _ = grid.emplace_back();
    std::cout << g*;
    p := std::make_shared<pair_of>();
    x := p*.a[0]&;
    p*.b.push_back(3);
    std::cout << x*;
    p*.a.push_back(3);
    std::cout << x*;
}
)");
    INFO(Catch::rangeToString(views(result)));
    CHECK(has(result, "invalidated-view", 11));
    CHECK(has(result, "invalidated-view", 17));
    CHECK(views(result).size() == 2);
}
