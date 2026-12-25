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

// The translation of `source` with the typed checks run, under the
// experiments `also`.
auto translate(const std::string& source, std::initializer_list<std::string_view> also = {},
               std::vector<std::string> rules = {}, bool defaults = true) -> cppfrontier::translation_result {
    auto options = cppfrontier::translation_options{};
    options.default_borrow_rules = defaults;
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

// The lines of the diagnostics that are warnings.
auto warned(const cppfrontier::translation_result& result) -> std::vector<std::uint32_t> {
    auto found = std::vector<std::uint32_t>{};
    for (const auto& issue : result.diagnostics) {
        if (issue.severity == cppfrontier::diagnostic_severity::warning) found.push_back(issue.span.begin.line);
    }
    return found;
}

// Every diagnostic, one per element.
auto all(const cppfrontier::translation_result& result) -> std::vector<std::string> {
    auto found = std::vector<std::string>{};
    for (const auto& issue : result.diagnostics) {
        found.push_back(issue.code + " " + std::to_string(issue.span.begin.line) + ": " + issue.message);
    }
    return found;
}

}

TEST_CASE("a pointer into a vector's element is invalidated by push_back", "[invalidated-view]") {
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

TEST_CASE("a string view is invalidated by assigning its string", "[invalidated-view]") {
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

TEST_CASE("a Cpp2 function that grows its inout vector invalidates an iterator", "[invalidated-view]") {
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

TEST_CASE("changing the range of a for loop is range-invalidated", "[invalidated-view]") {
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

TEST_CASE("element assignment and erase loops keep borrows valid", "[invalidated-view]") {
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

TEST_CASE("the check is on by default and off with check_invalidated_view", "[invalidated-view]") {
    const auto source = std::string{R"(main: () = {
    v: std::vector<int> = (1, 2, 3);
    p := v[0]&;
    v.push_back(4);
    std::cout << p*;
}
)"};
    auto options = cppfrontier::translation_options{};
    CHECK(has(cppfrontier::test::translate_typed(source, options), "invalidated-view", 5));
    options.check_invalidated_view = false;
    CHECK(views(cppfrontier::test::translate_typed(source, options)).empty());
}

TEST_CASE("a borrow invalidated on one path is maybe-invalidated-view", "[invalidated-view]") {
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

TEST_CASE("a borrow of a local whose scope ended is invalidated-view", "[invalidated-view]") {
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

TEST_CASE("an invalidation in a loop reaches the next iteration", "[invalidated-view]") {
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

TEST_CASE("a Cpp2 member function is summarized from its body", "[invalidated-view]") {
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

TEST_CASE("forward arguments and explicit moves", "[invalidated-view]") {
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

TEST_CASE("the default borrow rules keep what node containers guarantee", "[invalidated-view]") {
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
    const auto without = translate(source, {}, {}, false);
    INFO(Catch::rangeToString(views(without)));
    CHECK(has(without, "invalidated-view", 5));
    CHECK(has(without, "invalidated-view", 10));
    CHECK(has(without, "invalidated-view", 16));
    const auto with = translate(source);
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

TEST_CASE("a Cpp1 class's shape and attributes say what it invalidates", "[invalidated-view]") {
    const auto result = translate(cpp1_classes);
    INFO(Catch::rangeToString(views(result)));
    CHECK_FALSE(has(result, "invalidated-view", 17));
    CHECK(has(result, "invalidated-view", 19));
    CHECK(has(result, "invalidated-view", 22));
}

TEST_CASE("a user's borrow rules attach attributes", "[invalidated-view]") {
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

TEST_CASE("a rule of a member type marks the class it names", "[invalidated-view]") {
    const auto source = std::string{R"(namespace lib {
template <typename T> struct ring {
    struct cursor_type { int index; };
    using cursor = cursor_type;
    T items[4]{};
    int size = 0;
    cursor first() { return cursor{0}; }
    void add(T value) { items[size++] = value; }
    T& at(cursor c) { return items[c.index]; }
};
}
main: () -> int = {
    r: lib::ring<int> = ();
    c := r.first();
    r.add(1);
    return r.at(c);
}
)"};
    const auto path = std::filesystem::temp_directory_path() / "cppfrontier-member-type-test.rules";
    const auto with = [&](std::string_view rules) {
        {
            auto file = std::ofstream{path};
            file << rules;
        }
        auto result = translate(source, {}, {path.string()});
        std::filesystem::remove(path);
        return result;
    };
    CHECK(has(with("lib::ring gsl::Owner\nlib::ring::cursor gsl::Pointer\n"), "invalidated-view", 16));
    CHECK_FALSE(has(with("lib::ring gsl::Owner\n"), "invalidated-view", 16));
}

TEST_CASE("without the default rules the standard library is not marked", "[invalidated-view]") {
    // Clang infers std::optional a gsl::Owner, which only the default rules
    // say here: the attribute Clang infers is not read.
    const auto source = std::string{R"(main: () -> int = {
    o: std::optional<int> = 1;
    p := o.value()&;
    o.reset();
    return p*;
}
)"};
    CHECK(has(translate(source), "invalidated-view", 5));
    const auto without = translate(source, {}, {}, false);
    INFO(Catch::rangeToString(views(without)));
    CHECK_FALSE(has(without, "invalidated-view", 5));
}

TEST_CASE("borrow rules files parse attributes onto declarations", "[invalidated-view]") {
    auto rules = cppfrontier::borrow_rules{};
    CHECK_FALSE(cppfrontier::parse_borrow_rules(R"(# a comment
std::list::insert   gsl::lifetime_const
std::unordered_map::insert [[cpp2::lifetime_const("addresses")]]
std::vector::insert cpp2::lifetime_const("handles")
std::min([[clang::lifetimebound]] _, [[clang::lifetimebound]] const T &)
lib::view           gsl::Pointer(int)
lib::release        cpp2::result("none") cpp2::invalidates
)", "a.rules", rules));
    const auto* insert = rules.find("std::list::insert");
    REQUIRE(insert != nullptr);
    CHECK(insert->marks.effect == cppfrontier::borrow_effect::lifetime_const);
    CHECK(rules.find("std::unordered_map::insert")->marks.effect == cppfrontier::borrow_effect::keeps_addresses);
    CHECK(rules.find("std::vector::insert")->marks.effect == cppfrontier::borrow_effect::keeps_handles);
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
    CHECK_FALSE(cppfrontier::parse_borrow_rules("lib::adopt(_, [[cpp2::takes_ownership]] _)\n", "e.rules", rules));
    CHECK(rules.find("lib::adopt", {"int", "int *"})->marks.owning == std::vector<std::size_t>{1});
    CHECK(cppfrontier::parse_borrow_rules("lib::adopt cpp2::takes_ownership\n", "f.rules", rules));
    CHECK_FALSE(cppfrontier::parse_borrow_rules("lib::fill(_, [[cpp2::reinitializes]] _) clang::reinitializes\n",
                                                "r.rules", rules));
    CHECK(rules.find("lib::fill", {"int", "int &"})->marks.reinitialized == std::vector<std::size_t>{1});
    CHECK(rules.find("lib::fill", {"int", "int &"})->marks.reinitializes_this);
    CHECK(cppfrontier::parse_borrow_rules("lib::fill cpp2::reinitializes\n", "r.rules", rules));
    CHECK_FALSE(cppfrontier::parse_borrow_rules("lib::watch cpp2::stores(\"none\")\n", "s.rules", rules));
    CHECK(rules.find("lib::watch")->marks.stores_nothing);
    CHECK(cppfrontier::parse_borrow_rules("lib::watch cpp2::stores(\"some\")\n", "t.rules", rules));
    CHECK_FALSE(cppfrontier::parse_borrow_rules("lib::callback gsl::Owner cpp2::erases\n", "u.rules", rules));
    CHECK(rules.find("lib::callback")->marks.erases);
    CHECK(rules.find("lib::callback")->marks.kind == cppfrontier::borrow_kind::owner);
    CHECK(cppfrontier::parse_borrow_rules("lib::callback cpp2::erases(\"all\")\n", "v.rules", rules));
    CHECK_FALSE(cppfrontier::parse_borrow_rules(R"(lib::job cpp2::runs
lib::job::wait cpp2::finishes
lib::job::release cpp2::stores("global") cpp2::finishes
)", "w.rules", rules));
    CHECK(rules.find("lib::job")->marks.runs);
    CHECK(rules.find("lib::job")->marks.erases);
    CHECK(rules.find("lib::job::wait")->marks.finishes);
    CHECK(rules.find("lib::job::release")->marks.finishes);
    CHECK_FALSE(rules.find("lib::job::release")->marks.stores_nothing);
    CHECK(cppfrontier::parse_borrow_rules("lib::job cpp2::runs(\"all\")\n", "x.rules", rules));
    CHECK(cppfrontier::rule_name("std::__cxx11::list<int, std::allocator<int>>::insert") == "std::list::insert");
    CHECK_FALSE(cppfrontier::parse_borrow_rules(R"(std::vector::push_back clang::lifetime_capture_by(this)
lib::keep(_, [[clang::lifetime_capture_by(this)]] _)
std::basic_string_view::basic_string_view([[clang::lifetimebound]] _*, _)
std::span::span([[clang::lifetimebound]] _(&)[_])
lib::named([[clang::lifetimebound]] _Tp)
)", "g.rules", rules));
    CHECK(rules.find("std::vector::push_back")->marks.captures);
    CHECK(rules.find("lib::keep", {"int", "const int *&"})->marks.captured == std::vector<std::size_t>{1});
    // A `_` that is not part of a name matches any text.
    const auto* view = rules.find("std::basic_string_view::basic_string_view", {"const _CharT *", "size_type"});
    REQUIRE(view != nullptr);
    CHECK(view->marks.bound == std::vector<std::size_t>{0});
    CHECK(rules.find("std::basic_string_view::basic_string_view", {"const basic_string_view &", "size_type"}) ==
          nullptr);
    CHECK(rules.find("std::span::span", {"type_identity_t<element_type> (&)[_ArrayExtent]"}) != nullptr);
    CHECK(rules.find("std::span::span", {"array<_Tp, _ArrayExtent> &"}) == nullptr);
    CHECK(rules.find("lib::named", {"_Tp"}) != nullptr);
    CHECK(rules.find("lib::named", {"int"}) == nullptr);
    CHECK(cppfrontier::parse_borrow_rules("lib::keep clang::lifetime_capture_by(other)\n", "h.rules", rules));
}

TEST_CASE("smart and weak pointers and borrows reached through a pointer stay valid", "[invalidated-view]") {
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

TEST_CASE("nested subscripts and member paths borrow their own parts", "[invalidated-view]") {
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

TEST_CASE("a literal subscript borrows its own element, apart from the others", "[invalidated-view]") {
    const auto result = translate(R"(pair_of: @struct type = {
    public a: std::vector<int> = (1);
    public b: std::vector<int> = (2);
}
main: () = {
    a: std::array<std::vector<int>, 2> = ();
    a[0].push_back(1);
    p := a[0][0]&;
    a[1].push_back(1);
    std::cout << p*;
    v: std::vector<std::vector<int>> = (2);
    v[0].push_back(1);
    q := v[0][0]&;
    v[1].push_back(2);
    v[1] = v[0];
    std::cout << q*;
    w: std::vector<pair_of> = (2);
    r := w[0].a[0]&;
    w[1].a.push_back(3);
    w[0].b.push_back(3);
    std::cout << r*;
}
)");
    INFO(Catch::rangeToString(views(result)));
    CHECK(views(result).empty());
}

TEST_CASE("a change to the same element, any element or the whole owner ends a subscript's borrow",
          "[invalidated-view]") {
    const auto result = translate(R"(main: () = {
    i := 1;
    a: std::array<std::vector<int>, 2> = ();
    a[0].push_back(1);
    a[1].push_back(1);
    p := a[0][0]&;
    a[0].push_back(2);
    std::cout << p*;
    p = a[0][0]&;
    a[i].push_back(2);
    std::cout << p*;
    p = a[i][0]&;
    a[1].push_back(2);
    std::cout << p*;
    p = a[0][0]&;
    a = std::array<std::vector<int>, 2>();
    std::cout << p*;
    v: std::vector<std::vector<int>> = (2);
    v[0].push_back(1);
    q := v[0][0]&;
    v.push_back(std::vector<int>());
    std::cout << q*;
    q = v[0][0]&;
    v.clear();
    std::cout << q*;
    q = v[0][0]&;
    v[0] = v[1];
    std::cout << q*;
}
)");
    INFO(Catch::rangeToString(views(result)));
    for (const auto line : {8, 11, 14, 17, 22, 25, 28}) {
        INFO(line);
        CHECK(has(result, "invalidated-view", static_cast<std::uint32_t>(line)));
    }
    CHECK(views(result).size() == 7);
}

namespace {

// A ring of two vectors whose `operator[]` is marked `marking`.
auto ring_source(const std::string& marking) -> std::string {
    return R"(#include "cpp2borrow.h"
struct ring {
    std::vector<std::vector<int>> slots = std::vector<std::vector<int>>(2);
    )" + marking + R"( std::vector<int>& operator[](int i) { return slots[i % 2]; }
};
two: (inout a: std::vector<int>, inout b: std::vector<int>) = { }
main: () = {
    r: ring = ();
    r[0].push_back(1);
    p := r[0][0]&;
    r[2].push_back(2);
    std::cout << p*;
    two(r[0], r[2]);
}
)";
}

auto conflicts(const cppfrontier::translation_result& result, std::uint32_t line) -> bool {
    return has(result, "exclusivity-violation", line);
}

}

TEST_CASE("an aliasing_index operator's literal indexes may name one element", "[invalidated-view]") {
    for (const auto* marking : {"[[cpp2::aliasing_index]]", "CPP2_ALIASING_INDEX"}) {
        INFO(marking);
        const auto result = translate(ring_source(marking), {"exclusivity"});
        INFO(Catch::rangeToString(views(result)));
        CHECK(has(result, "invalidated-view", 12));
        CHECK(conflicts(result, 13));
    }
    const auto plain = translate(ring_source(""), {"exclusivity"});
    INFO(Catch::rangeToString(views(plain)));
    CHECK(views(plain).empty());
    CHECK_FALSE(conflicts(plain, 13));
}

TEST_CASE("a borrow rule marks an operator aliasing_index", "[invalidated-view]") {
    const auto path = std::filesystem::temp_directory_path() / "cppfrontier-aliasing-index-test.rules";
    {
        auto file = std::ofstream{path};
        file << "ring::operator[]  cpp2::aliasing_index\n";
    }
    const auto result = translate(ring_source(""), {"exclusivity"}, {path.string()});
    std::filesystem::remove(path);
    INFO(Catch::rangeToString(views(result)));
    CHECK(has(result, "invalidated-view", 12));
    CHECK(conflicts(result, 13));
    auto rules = cppfrontier::borrow_rules{};
    CHECK_FALSE(cppfrontier::parse_borrow_rules("ns::ring::operator[]  cpp2::aliasing_index\n", "r.rules", rules));
    const auto* rule = rules.find("ns::ring::operator[]");
    REQUIRE(rule != nullptr);
    CHECK(rule->marks.aliasing_index);
}

TEST_CASE("assigning an owner an empty list ends its borrows", "[invalidated-view]") {
    const auto result = translate(R"(main: () = {
    i := 1;
    a: std::array<std::vector<int>, 2> = ();
    a[0].push_back(1);
    p := a[i][0]&;
    a = ();
    std::cout << p*;
    v: std::vector<std::vector<int>> = (2);
    v[0].push_back(1);
    q := v[0][0]&;
    v = ();
    std::cout << q*;
}
)");
    INFO(Catch::rangeToString(views(result)));
    CHECK(has(result, "invalidated-view", 7));
    CHECK(has(result, "invalidated-view", 12));
    CHECK(views(result).size() == 2);
}

TEST_CASE("a borrow stored into a part of a local is followed through it", "[invalidated-view]") {
    const auto result = translate(R"(holder: type = {
    public target: *std::vector<int>;
    operator=: (out this, p: *std::vector<int>) = { target = p; }
    grow: (inout this) = { target*.push_back(1); }
    set: (inout this, p: *std::vector<int>) = { target = p; }
}
main: () = {
    v: std::vector<int> = (1, 2, 3);
    e := v[0]&;
    h: holder = (v&);
    h.grow();
    std::cout << e*;
    w: std::vector<int> = (1);
    f := w[0]&;
    k: holder = (v&);
    k.set(w&);
    k.target*.push_back(2);
    std::cout << f*;
    x: std::vector<int> = (1);
    g := x[0]&;
    k.grow();
    std::cout << g*;
    u: std::vector<int> = (1);
    m: holder = (u&);
    m.target = v&;
    e2 := v[0]&;
    m.grow();
    std::cout << e2* << h.target*.ssize() << k.target*.ssize() << m.target*.ssize();
}
)");
    INFO(Catch::rangeToString(views(result)));
    CHECK(has(result, "invalidated-view", 12));
    CHECK(has(result, "invalidated-view", 18));
    CHECK(has(result, "invalidated-view", 28));
    CHECK(views(result).size() == 3);
}

TEST_CASE("a container of views holds what its insertions refer into", "[invalidated-view]") {
    const auto result = translate(R"(fill: (inout views: std::vector<std::string_view>, s: std::string) = { views.push_back(s); }
main: () = {
    s: std::string = "a string long enough to live on the heap";
    views: std::vector<std::string_view> = ();
    views.push_back(s);
    s = "other";
    std::cout << views.size();
    std::cout << views[0];
    t: std::string = "another string long enough to live on the heap";
    more: std::vector<std::string_view> = ();
    fill(more, t);
    t.clear();
    for more do (view) { std::cout << view; }
    u: std::string = "a third string long enough to live on the heap";
    m: std::map<std::string_view, int> = ();
    m[u] = 1;
    first := m.begin()*.first;
    u = "x";
    std::cout << first;
}
)");
    INFO(Catch::rangeToString(views(result)));
    CHECK_FALSE(has(result, "invalidated-view", 7));
    CHECK(has(result, "invalidated-view", 8));
    CHECK(has(result, "invalidated-view", 13));
    CHECK(views(result).size() == 2);
}

TEST_CASE("a closure refers into what its captures do", "[invalidated-view]") {
    const auto result = translate(R"(main: () = {
    s: std::string = "a string long enough to live on the heap";
    sv: std::string_view = s;
    show := :() = std::cout << sv$;
    s = "other";
    show();
    w: std::vector<int> = (1);
    q := w[0]&;
    grow := :() = w&$*.push_back(1);
    std::cout << q*;
    grow();
    std::cout << q*;
    n: std::vector<int> = (1);
    look := :() = std::cout << n&$*.size();
    r := n[0]&;
    look();
    std::cout << r*;
}
)");
    INFO(Catch::rangeToString(views(result)));
    CHECK(has(result, "invalidated-view", 6));
    CHECK_FALSE(has(result, "invalidated-view", 10));
    CHECK(has(result, "invalidated-view", 12));
    CHECK(views(result).size() == 2);
}

TEST_CASE("a change through a pointer parameter invalidates what it points to", "[invalidated-view]") {
    const auto result = translate(R"(grow: (p: *std::vector<int>) = { p*.push_back(1); }
local: (p: *std::vector<int>) = {
    e := p*[0]&;
    p*.push_back(1);
    std::cout << e*;
}
main: () = {
    v: std::vector<int> = (1, 2, 3);
    e := v[0]&;
    grow(v&);
    std::cout << e*;
    pv := v&;
    f := v[0]&;
    std::cout << f*;
}
)");
    INFO(Catch::rangeToString(views(result)));
    CHECK(has(result, "invalidated-view", 5));
    CHECK(has(result, "invalidated-view", 11));
    CHECK(views(result).size() == 2);
}

TEST_CASE("a method that changes one member keeps borrows of another", "[invalidated-view]") {
    const auto result = translate(R"(two: type = {
    public a: std::vector<int> = (1);
    public b: std::vector<int> = (2);
    grow_a: (inout this) = { a.push_back(1); }
    grow_both: (inout this) = { grow_a(); this.b.push_back(2); }
}
main: () = {
    t: two = ();
    p := t.b[0]&;
    t.grow_a();
    std::cout << p*;
    t.grow_both();
    std::cout << p*;
}
)");
    INFO(Catch::rangeToString(views(result)));
    CHECK(has(result, "invalidated-view", 13));
    CHECK(views(result).size() == 1);
}

TEST_CASE("a virtual call runs the overriders the program defines", "[invalidated-view]") {
    const auto result = translate(R"(shape: @interface type = {
    grow: (inout this, inout v: std::vector<int>);
}
keeper: type = {
    this: shape = ();
    grow: (override inout this, inout v: std::vector<int>) = { v[0] = 1; }
}
pusher: type = {
    this: shape = ();
    grow: (override inout this, inout v: std::vector<int>) = { _ = v.ssize(); }
}
main: () = {
    v: std::vector<int> = (1, 2, 3);
    k: keeper = ();
    s: *shape = k&;
    e := v[0]&;
    s*.grow(v);
    std::cout << e*;
}
)");
    INFO(Catch::rangeToString(views(result)));
    CHECK(views(result).empty());
}

TEST_CASE("a virtual call invalidates what one of its overriders does", "[invalidated-view]") {
    const auto result = translate(R"(shape: @interface type = {
    grow: (inout this, inout v: std::vector<int>);
}
keeper: type = {
    this: shape = ();
    grow: (override inout this, inout v: std::vector<int>) = { v[0] = 1; }
}
pusher: type = {
    this: shape = ();
    grow: (override inout this, inout v: std::vector<int>) = { v.push_back(1); }
}
main: () = {
    v: std::vector<int> = (1, 2, 3);
    k: keeper = ();
    s: *shape = k&;
    e := v[0]&;
    s*.grow(v);
    std::cout << e*;
    f := v[0]&;
    k.grow(v);
    std::cout << f*;
}
)");
    INFO(Catch::rangeToString(views(result)));
    CHECK(has(result, "invalidated-view", 18));
    CHECK(views(result).size() == 1);
}

TEST_CASE("a virtual call on an object of known dynamic type runs its own body", "[invalidated-view]") {
    const auto result = translate(R"(struct widget {
    std::vector<int> items{1, 2};
    std::string title = "w";
    virtual void refresh() { title += "!"; }
    virtual void rename() final { title += "?"; }
    virtual ~widget() = default;
};
struct panel { widget w; };
inline void touch(panel& p) { p.w.refresh(); }
main: () = {
    w: widget = ();
    e := w.items[0]&;
    w.refresh();
    w.rename();
    std::cout << e*;
    p: panel = ();
    f := p.w.items[0]&;
    touch(p);
    p.w.refresh();
    std::cout << f*;
}
)");
    INFO(Catch::rangeToString(views(result)));
    CHECK(views(result).empty());
}

TEST_CASE("a virtual call through a reference or pointer may run any override", "[invalidated-view]") {
    const auto result = translate(R"(struct widget {
    std::vector<int> items{1, 2};
    std::string title = "w";
    virtual void refresh() { title += "!"; }
    virtual ~widget() = default;
};
inline void touch(widget& w) { w.refresh(); }
main: () = {
    w: widget = ();
    r: *widget = w&;
    e := w.items[0]&;
    r*.refresh();
    std::cout << e*;
    f := w.items[0]&;
    touch(w);
    std::cout << f*;
}
)");
    const auto found = views(result);
    INFO(Catch::rangeToString(found));
    REQUIRE(found.size() == 2);
    CHECK(found[0] == "invalidated-view 13: e refers into w, which 'r*.refresh()' on line 12 may invalidate - "
                      "'widget::refresh' may run an override, so it is assumed to change w; if it does not, mark it "
                      "'gsl::lifetime_const' or give it a borrow rule");
    CHECK(found[1] == "invalidated-view 16: f refers into w, which 'touch(w)' on line 15 may invalidate - the body of "
                      "'touch' or of a function it calls is not known here, so it is assumed to change w; if it does "
                      "not, mark it 'gsl::lifetime_const' or give it a borrow rule");
    CHECK(warned(result) == std::vector<std::uint32_t>{13, 16});
}

TEST_CASE("a message says what to do, and when a change is assumed, why", "[invalidated-view]") {
    const auto result = translate(R"(int audit(std::vector<int>& v);
count: (inout v: std::vector<int>) -> int = audit(v);
grow: (inout v: std::vector<int>) = { v.push_back(audit(v)); }
main: () = {
    v: std::vector<int> = (1, 2);
    p := v[0]&;
    _ = count(v);
    std::cout << p*;
    q := v[0]&;
    grow(v);
    std::cout << q*;
    r: *int = nullptr;
    {
        w: std::vector<int> = (1, 2);
        r = w[0]&;
    }
    std::cout << r*;
    for v do (e) { _ = audit(v); }
}
)");
    const auto found = views(result);
    INFO(Catch::rangeToString(found));
    REQUIRE(found.size() == 4);
    CHECK(found[0] == "invalidated-view 8: p refers into v, which 'count(v)' on line 7 may invalidate - the body of "
                      "'count' or of a function it calls is not known here, so it is assumed to change v; if it does "
                      "not, mark it 'gsl::lifetime_const' or give it a borrow rule");
    CHECK(found[1] == "invalidated-view 11: q refers into v, which 'grow(v)' on line 10 may invalidate - take q again "
                      "after the change, or copy what it refers to before it");
    CHECK(found[2].ends_with(" - declare w in a scope that holds the use of r"));
    CHECK(found[3].ends_with(" - the body of 'audit' or of a function it calls is not known here, so it is assumed "
                             "to change v; if it does not, mark it 'gsl::lifetime_const' or give it a borrow rule"));
    CHECK(warned(result) == std::vector<std::uint32_t>{8, 18});
}

TEST_CASE("a change shown by a rule or a body on some path is an error over an assumed one", "[invalidated-view]") {
    const auto result = translate(R"(void touch(std::vector<int>& v);
main: () = {
    v: std::vector<int> = (1, 2);
    x := v[0]&;
    touch(v);
    v.push_back(3);
    std::cout << x*;
    y := v[0]&;
    if std::cin.good() { touch(v); }
    else { v.push_back(4); }
    std::cout << y*;
    z := v[0]&;
    touch(v);
    std::cout << z*;
}
)");
    const auto found = views(result);
    INFO(Catch::rangeToString(found));
    REQUIRE(found.size() == 3);
    CHECK(found[0].starts_with("invalidated-view 7: x refers into v, which 'v.push_back(3)' on line 6"));
    CHECK(found[1].starts_with("invalidated-view 11: y refers into v, which 'v.push_back(4)' on line 10"));
    CHECK(found[2].starts_with("invalidated-view 14: z refers into v, which 'touch(v)' on line 13"));
    CHECK(warned(result) == std::vector<std::uint32_t>{14});
}

TEST_CASE("an object made by a constructor whose body is not known is assumed to keep what it takes",
          "[invalidated-view]") {
    const auto result = translate(R"(struct opaque {
    int* p;
    opaque(int& x);
    int get() const { return *p; }
};
struct opaque_ptr {
    int* p;
    opaque_ptr(int* x);
    int get() const { return *p; }
};
struct holder {
    int* p;
    holder(int& x) : p(&x) {}
    int get() const { return *p; }
};
main: () -> int = {
    v: std::vector<int> = (1, 2, 3);
    o: opaque = (v[0]);
    q: opaque_ptr = (v[1]&);
    c := o;
    h: holder = (v[2]);
    v.push_back(4);
    return o.get() + q.get() + c.get() + h.get();
}
)");
    const auto found = views(result);
    INFO(Catch::rangeToString(found));
    REQUIRE(found.size() == 4);
    CHECK(found[0] == "invalidated-view 23: o refers into v, which 'v.push_back(4)' on line 22 may invalidate - take o "
                      "again after the change, or copy what it refers to before it; o is only assumed to keep v: the "
                      "constructor that made it is not known here, stores elsewhere than into its object, or makes a "
                      "class not marked 'gsl::Pointer' - define the constructor where it is seen, take that parameter "
                      "by value if it does not keep it, or mark the class 'gsl::Pointer' if it does");
    CHECK(found[3].ends_with("take h again after the change, or copy what it refers to before it"));
    CHECK(warned(result) == std::vector<std::uint32_t>{23, 23, 23});
}

TEST_CASE("a constructor whose body is not known may keep each reference argument of a class that refers",
          "[invalidated-view]") {
    const auto result = translate(R"(struct two { int* a; int* b; two(int& x, int& y); };
struct pair_view { const int* a; const int* b; pair_view(const int& x, const int& y); };
struct count { int n; count(const int& x); };
inline pair_view make(const int& x, std::vector<int>& y) { return pair_view(x, y[1]); }
main: () = {
    x := 1;
    y: std::vector<int> = (1, 2);
    t: two = (x, y[1]);
    p: pair_view = (x, y[1]);
    c: count = (y[0]);
    m := make(x, y);
    y.push_back(3);
    std::cout << t.a* << p.a* << c.n << m.a* << x;
}
)");
    const auto found = views(result);
    INFO(Catch::rangeToString(found));
    REQUIRE(found.size() == 3);
    CHECK(found[0].starts_with("maybe-invalidated-view 13: t may refer into y"));
    CHECK(found[1].starts_with("maybe-invalidated-view 13: p may refer into y"));
    CHECK(found[2].starts_with("maybe-invalidated-view 13: m may refer into y"));
    CHECK(warned(result) == std::vector<std::uint32_t>{13, 13, 13});
}

TEST_CASE("std::get_if borrows the alternative of what its pointer points to", "[invalidated-view]") {
    const auto result = translate(R"(main: () = {
    v: std::variant<int, std::string> = 1;
    p := std::get_if<0>(v&);
    v = std::string("a string long enough to live on the heap");
    std::cout << (p != nullptr);
}
)");
    INFO(Catch::rangeToString(views(result)));
    CHECK(has(result, "invalidated-view", 5));
}

TEST_CASE("a Cpp1 member call changes what its body changes", "[invalidated-view]") {
    const auto result = translate(R"(#include <iostream>
#include <vector>
struct box {
    std::vector<int> items{1, 2};
    int& first() { return items[0]; }
    const int& first() const { return items[0]; }
    int count() { items.push_back(0); return 1; }
    int count() const { return 2; }
    int* raw() { return items.data(); }
    const int* raw() const { return items.data(); }
    std::vector<int>::iterator start() { return items.begin(); }
    std::vector<int>::const_iterator start() const { return items.begin(); }
    int& other() & { return items[0]; }
    const int& other() const& { return items[0]; }
    int& wide(long) { return items[0]; }
    const int& wide(int) const { return items[0]; }
};
int& pick(box& b) { return b.items[0]; }
const int& pick(const box& b) { return b.items[0]; }
void pick2(box& b) { b.items.clear(); }
void pick2(const box&) { }
main: () = {
    b: box = ();
    p := b.items[0]&;
    _ = b.first();
    std::cout << p*;
    _ = b.count();
    std::cout << p*;
    q := b.items[0]&;
    _ = b.raw();
    _ = b.start();
    _ = b.other();
    _ = pick(b);
    std::cout << q*;
    r := b.items[0]&;
    x: long = 1;
    _ = b.wide(x);
    std::cout << r*;
    t := b.items[0]&;
    pick2(b);
    std::cout << t*;
}
)");
    INFO(Catch::rangeToString(views(result)));
    CHECK(has(result, "invalidated-view", 28));
    CHECK(has(result, "invalidated-view", 41));
    CHECK(views(result).size() == 2);
}

TEST_CASE("a copy-on-write container's non-const begin changes it", "[invalidated-view]") {
    const auto result = translate(R"(#include <iostream>
#include <memory>
#include <vector>
template<typename T> class cow_list {
    std::shared_ptr<std::vector<T>> data_ = std::make_shared<std::vector<T>>();
    void detach() { if (data_.use_count() > 1) data_ = std::make_shared<std::vector<T>>(*data_); }
public:
    using iterator = typename std::vector<T>::iterator;
    using const_iterator = typename std::vector<T>::const_iterator;
    iterator begin() { detach(); return data_->begin(); }
    iterator end() { detach(); return data_->end(); }
    const_iterator begin() const { return data_->cbegin(); }
    const_iterator end() const { return data_->cend(); }
    T& operator[](std::size_t i) { detach(); return (*data_)[i]; }
    const T& operator[](std::size_t i) const { return (*data_)[i]; }
    T& at(std::size_t i) { return (*data_)[i]; }
    const T& at(std::size_t i) const { return (*data_)[i]; }
    void push_back(const T& x) { detach(); data_->push_back(x); }
    std::size_t size() const { return data_->size(); }
};
main: () = {
    l: cow_list<int> = ();
    l.push_back(1);
    p := l.at(0)&;
    _ = l.begin();
    std::cout << p*;
    q := l.at(0)&;
    _ = l[0];
    std::cout << q*;
    r := l.at(0)&;
    _ = l.at(0);
    std::cout << r* << l.size();
}
)");
    INFO(Catch::rangeToString(views(result)));
    CHECK(has(result, "invalidated-view", 26));
    CHECK(has(result, "invalidated-view", 29));
    CHECK(views(result).size() == 2);
}

TEST_CASE("each capture of a closure refers into what its own expression did", "[invalidated-view]") {
    const auto result = translate(R"(main: () = {
    items: std::vector<int> = (1, 2);
    out: std::vector<int> = ();
    e := items[0]&;
    copy := :() = { for items&$* do (x) { out&$*.push_back(x); } };
    copy();
    std::cout << e* << out.ssize();
    grow := :() = items&$*.push_back(3);
    grow();
    std::cout << e*;
}
)");
    INFO(Catch::rangeToString(views(result)));
    CHECK(has(result, "invalidated-view", 10));
    CHECK(views(result).size() == 1);
}

TEST_CASE("an argument converted for a reference parameter is not changed by the call", "[invalidated-view]") {
    const auto result = translate(R"(main: () = {
    s: std::string = "a string long enough to live on the heap";
    views: std::vector<std::string_view> = ();
    p := s[0]&;
    views.push_back(s);
    std::cout << p* << views[0];
}
)");
    INFO(Catch::rangeToString(views(result)));
    CHECK(views(result).empty());
}

TEST_CASE("a Cpp1 body's change through a pointer it holds is one owner deeper", "[invalidated-view]") {
    const auto result = translate(R"(#include <iostream>
#include <memory>
#include <vector>
struct boxed {
    std::unique_ptr<std::vector<int>> p = std::make_unique<std::vector<int>>(2, 0);
    std::vector<int>* raw() { return p.get(); }
    int& first() { return (*p)[0]; }
    void add(int x) { p->push_back(x); }
    void write(int x) { (*p)[0] = x; }
};
struct [[gsl::Owner(int)]] raw_box {
    std::vector<int>* p = new std::vector<int>(2, 0);
    ~raw_box() { delete p; }
    std::vector<int>* get() { return p; }
    void drop() { delete p; }
    void renew() { p->~vector(); new (p) std::vector<int>(); }
};
main: () = {
    b: boxed = ();
    e := b.first()&;
    r := b.raw();
    b.write(1);
    std::cout << e*;
    b.add(1);
    std::cout << r*.size();
    std::cout << e*;
    c: raw_box = ();
    s := c.get();
    c.drop();
    std::cout << s*.size();
    d: raw_box = ();
    t := d.get();
    d.renew();
    std::cout << t*.size();
}
)");
    INFO(Catch::rangeToString(views(result)));
    CHECK(has(result, "invalidated-view", 26));
    CHECK(has(result, "invalidated-view", 30));
    CHECK(has(result, "invalidated-view", 34));
    CHECK(views(result).size() == 3);
}

TEST_CASE("a generic lambda in a Cpp1 body changes what its specializations change", "[invalidated-view]") {
    const auto result = translate(R"(#include <iostream>
#include <variant>
#include <vector>
inline void grow_all(std::vector<int>& v) { auto f = [&](auto x) { v.push_back(x); }; f(1); }
tag: @struct type = { label: std::string = "?"; }
entity: type = {
    public parts: std::vector<std::variant<int, tag>> = ();
    name: (this) -> std::string = {
        for parts do (c) {
            if c is tag { return (c as tag).label; }
        }
        return "x";
    }
}
main: () = {
    e: entity = ();
    e.parts.push_back(tag());
    p := std::get_if<tag>(e.parts[0]&);
    std::cout << e.name() << p*.label;
    v: std::vector<int> = (1);
    q := v[0]&;
    grow_all(v);
    std::cout << q*;
}
)");
    INFO(Catch::rangeToString(views(result)));
    CHECK(has(result, "invalidated-view", 23));
    CHECK(views(result).size() == 1);
}

TEST_CASE("a Cpp1 body's change through a pointer argument is of what it points to", "[invalidated-view]") {
    const auto result = translate(R"(#include <iostream>
#include <vector>
void grow(std::vector<int>* v) { v->push_back(1); }
void write(std::vector<int>* v) { (*v)[0] = 2; }
void grow2(std::vector<int>** v) { (*v)->push_back(1); }
struct cursor {
    std::vector<int>* target = nullptr;
    void bind(std::vector<int>& v) { target = &v; }
    void add(int x) { target->push_back(x); }
};
main: () = {
    v: std::vector<int> = (1, 2);
    e := v[0]&;
    write(v&);
    std::cout << e*;
    grow(v&);
    std::cout << e*;
    f := v[0]&;
    pv := v&;
    grow2(pv&);
    std::cout << f*;
    g := v[0]&;
    c: cursor = ();
    c.bind(v);
    std::cout << g*;
    c.add(2);
    std::cout << g*;
}
)");
    INFO(Catch::rangeToString(views(result)));
    CHECK(has(result, "invalidated-view", 17));
    CHECK(has(result, "invalidated-view", 21));
    CHECK(has(result, "invalidated-view", 27));
    CHECK(views(result).size() == 3);
}

TEST_CASE("a pointer to a pointer refers into what the pointer does", "[invalidated-view]") {
    const auto result = translate(R"(grow: (pp: **std::vector<int>) = { pp**.push_back(1); }
main: () = {
    v: std::vector<int> = (1, 2);
    e := v[0]&;
    p := v&;
    pp := p&;
    pp**.push_back(3);
    std::cout << e*;
    f := v[0]&;
    grow(pp);
    std::cout << f*;
    g := v[0]&;
    pp**[0] = 1;
    std::cout << g*;
}
)");
    INFO(Catch::rangeToString(views(result)));
    CHECK(has(result, "invalidated-view", 8));
    CHECK(has(result, "invalidated-view", 11));
    CHECK(views(result).size() == 2);
}

TEST_CASE("a call that runs no body known here may store a borrow of an argument into another, assumed",
          "[invalidated-view][escaping-store]") {
    const auto source = std::string{R"(#include "cpp2borrow.h"
struct node { node* next = nullptr; int v = 0; };
void link(node& a, node& b);
void count(std::vector<int>& v, int& x);
CPP2_STORES_NONE void watch(std::vector<int*>& v, int& x);
void keep(std::vector<int*>& v, int& x);
s_link: () = {
    a: node = ();
    {
        c: node = ();
        link(a, c);
    }
    std::cout << a.next*.v;
}
s_count: () = {
    v: std::vector<int> = ();
    x := 1;
    count(v, x);
    x = 2;
    std::cout << v.size();
}
s_keep: () = {
    v: std::vector<*int> = ();
    w: std::vector<*int> = ();
    x: std::vector<int> = (1, 2);
    keep(v, x[0]);
    watch(w, x[0]);
    x.push_back(3);
    std::cout << v.ssize() << w.ssize();
}
)"};
    const auto result = translate(source);
    INFO(Catch::rangeToString(views(result)));
    const auto found = views(result);
    REQUIRE(found.size() == 2);
    CHECK(found[0].starts_with("invalidated-view 13: a refers into c, declared on line 10, whose scope has ended"));
    CHECK(found[0].find("; a is only assumed to hold a borrow of c: a call that runs no body known here may store") !=
          std::string::npos);
    CHECK(found[1].starts_with("invalidated-view 29: v refers into x"));
    CHECK(warned(result) == std::vector<std::uint32_t>{13, 29});
    // A rule says what it stores.
    const auto path = std::filesystem::temp_directory_path() / "cppfrontier-stores-none-test.rules";
    {
        auto file = std::ofstream{path};
        file << "link cpp2::stores(\"none\")\nkeep cpp2::stores(none)\n";
    }
    const auto ruled = translate(source, {}, {path.string()});
    std::filesystem::remove(path);
    INFO(Catch::rangeToString(views(ruled)));
    CHECK(views(ruled).empty());
}

TEST_CASE("a Cpp1 body's returned values say what its result refers into", "[invalidated-view]") {
    const auto result = translate(R"(#include <span>
inline int g = 0;
inline int& first(std::vector<int>& v) { return v[0]; }
inline int* data_of(std::vector<int>& v) { return v.data(); }
inline int& rec(std::vector<int>& v, int n) { return n > 0 ? rec(v, n - 1) : v[0]; }
inline int* global_ptr(std::vector<int>& v) { (void)v; return &g; }
inline int* fresh(std::vector<int>& v) { (void)v; return new int(1); }
inline std::span<int> all(std::vector<int>& v) { return v; }
inline std::span<int> none(std::vector<int>& v) { static int a[3]; (void)v; return a; }
struct pr { int* p; int n; };
inline pr make_pr(std::vector<int>& v) { return {v.data(), 1}; }
inline std::vector<int>::iterator first_it(std::vector<int>& v) { auto it = v.begin(); return it; }
main: () = {
    v: std::vector<int> = (1, 2, 3);
    a := first(v)&;
    b := data_of(v);
    c := rec(v, 3)&;
    d := global_ptr(v);
    e := fresh(v);
    f := all(v);
    h := none(v);
    i := make_pr(v);
    j := first_it(v);
    v.push_back(4);
    std::cout << a* << b* << c* << d* << e* << f[0] << h[0] << i.p* << j*;
}
)");
    INFO(Catch::rangeToString(views(result)));
    const auto found = views(result);
    for (const auto* name : {"a", "b", "c", "f", "i", "j"}) {
        INFO(name);
        CHECK(std::ranges::any_of(found, [&](const std::string& each) {
            return each.starts_with("invalidated-view 25: " + std::string{name} + " refers into v");
        }));
    }
    CHECK(found.size() == 6);
    CHECK(warned(result).empty());
}

TEST_CASE("a call that runs no body known here returns a borrow of its operands, assumed", "[invalidated-view]") {
    const auto result = translate(R"(#include <functional>
const int& pick(const std::vector<int>& v);
inline const int& via_bodiless(const std::vector<int>& v) { return pick(v); }
struct base { virtual const int& at(const std::vector<int>& v) const { return v[0]; } virtual ~base() = default; };
using fn_t = std::function<const int&(const std::vector<int>&)>;
f: (b: base, call: fn_t) = {
    v: std::vector<int> = (1, 2, 3);
    r := via_bodiless(v)&;
    s := b.at(v)&;
    t := call(v)&;
    v.push_back(4);
    std::cout << r* << s* << t*;
}
)");
    INFO(Catch::rangeToString(views(result)));
    const auto found = views(result);
    REQUIRE(found.size() == 3);
    CHECK(found[0].starts_with("invalidated-view 12: r refers into v"));
    // A virtual call may run an override, and a `std::function` calls through a pointer.
    CHECK(found[1].starts_with("maybe-invalidated-view 12: s may refer into v"));
    CHECK(found[2].starts_with("maybe-invalidated-view 12: t may refer into v"));
    CHECK(warned(result) == std::vector<std::uint32_t>{12, 12, 12});
}

TEST_CASE("a function with no body here returns a borrow of its object and its reference and pointer arguments",
          "[invalidated-view]") {
    const auto result = translate(R"(const int& pick(const std::vector<int>& v);
const int* find_in(const std::vector<int>* v);
const int& at(const std::vector<int>& v, std::size_t i);
struct finder { const int* first(const std::vector<int>& v) const; };
main: () = {
    v: std::vector<int> = (1, 2);
    r := pick(v)&;
    v.push_back(3);
    std::cout << r*;
    q := find_in(v&);
    v.push_back(4);
    std::cout << q*;
    f: finder = ();
    s := f.first(v);
    v.push_back(5);
    std::cout << s*;
    i: std::size_t = 0;
    a := at(v, i)&;
    i = 1;
    std::cout << a*;
}
)");
    INFO(Catch::rangeToString(views(result)));
    const auto found = views(result);
    REQUIRE(found.size() == 3);
    // Each is a warning that says what it assumed.
    for (const auto& each : found) CHECK(each.find("is only assumed to refer into v: no body of the function") != std::string::npos);
    CHECK(has(result, "invalidated-view", 9));
    CHECK(has(result, "invalidated-view", 12));
    // `s` may refer into `f` instead.
    CHECK(has(result, "maybe-invalidated-view", 16));
    CHECK(found[2].find("s may refer into v, which 'v.push_back(5)' on line 15 may invalidate - ") != std::string::npos);
    CHECK(std::ranges::all_of(result.diagnostics, [](const cppfrontier::diagnostic& value) {
        return value.code.find("invalidated-view") == std::string::npos || value.severity == cppfrontier::diagnostic_severity::warning;
    }));
}

TEST_CASE("a reference member is a pointer member that is never null", "[invalidated-view]") {
    const auto result = translate(R"(#include <iostream>
#include <vector>
struct adder {
    std::vector<int>& v;
    int count = 0;
    explicit adder(std::vector<int>& x) : v(x) {}
    void add(int n) { v.push_back(n); ++count; }
    void bump() { ++count; }
    int first() { return v[0]; }
};
struct padder {
    std::vector<int>* v;
    explicit padder(std::vector<int>* x) : v(x) {}
    void add(int n) { v->push_back(n); }
};
struct viewer {
    const std::vector<int>& v;
    int count = 0;
    explicit viewer(const std::vector<int>& x) : v(x) {}
    int total() { ++count; return v[0] + v[1]; }
};
void fill(std::vector<int>& v) { adder a(v); a.add(1); }
void touch(std::vector<int>& v) { adder a(v); a.bump(); }
main: () = {
    w: std::vector<int> = (1, 2);
    e := w[0]&;
    a: adder = (w);
    a.add(3);
    std::cout << e*;
    f := w[0]&;
    b: padder = (w&);
    b.add(3);
    std::cout << f*;
    g := w[0]&;
    c := adder(w);
    c.add(4);
    std::cout << g*;
    h := w[0]&;
    k: adder = (w);
    k.bump();
    std::cout << k.first() << h*;
    d: viewer = (w);
    std::cout << d.total() << h*;
    fill(w);
    std::cout << h*;
    i := w[0]&;
    touch(w);
    std::cout << i*;
}
)");
    INFO(Catch::rangeToString(views(result)));
    CHECK(has(result, "invalidated-view", 29));
    CHECK(has(result, "invalidated-view", 33));
    CHECK(has(result, "invalidated-view", 37));
    CHECK(has(result, "invalidated-view", 45));
    CHECK(views(result).size() == 4);
}

TEST_CASE("node containers' insertions keep their behaviour through a holder of the container",
          "[invalidated-view]") {
    const auto source = std::string{R"(main: () = {
    m: std::map<int, int> = ();
    m[1] = 2;
    r := m[1]&;
    m.insert(std::pair(2, 3));
    std::cout << r*;
    s: std::set<int> = (1, 2);
    i := s.begin();
    s.insert(3);
    std::cout << i*;
    n := m.begin();
    m.emplace(4, 5);
    std::cout << n*.second;
}
)"};
    const auto without = translate(source, {}, {}, false);
    INFO(Catch::rangeToString(views(without)));
    CHECK(has(without, "invalidated-view", 6));
    CHECK(has(without, "invalidated-view", 10));
    CHECK(has(without, "invalidated-view", 13));
    CHECK(views(without).size() == 3);
    const auto with = translate(source);
    INFO(Catch::rangeToString(views(with)));
    CHECK(views(with).empty());
}

TEST_CASE("a const member function's body decides what it changes", "[invalidated-view]") {
    const auto result = translate(R"(#include <iostream>
#include <vector>
struct table {
    mutable std::vector<int> cache;
    std::vector<int> items{1, 2};
    const int& get(int i) const { cache.push_back(i); return cache.back(); }
    std::size_t size() const { return items.size(); }
};
main: () = {
    t: table = ();
    r := t.get(1)&;
    s := t.items[0]&;
    t.get(2);
    std::cout << r* << s*;
    q := t.get(3)&;
    std::cout << t.size();
    std::cout << q*;
}
)");
    INFO(Catch::rangeToString(views(result)));
    CHECK(has(result, "invalidated-view", 14));
    REQUIRE(views(result).size() == 1);
    CHECK(views(result).front().find(": r refers into t") != std::string::npos);
}

TEST_CASE("a change to one member keeps the borrows of the others", "[invalidated-view]") {
    const auto result = translate(R"(#include <iostream>
#include <mutex>
#include <vector>
class guarded {
    mutable std::mutex m;
    std::vector<int> items{1, 2, 3};
public:
    std::size_t size() const { std::lock_guard<std::mutex> lock(m); return items.size(); }
    const int& first() const { std::lock_guard<std::mutex> lock(m); return items[0]; }
    void add(int x) { std::lock_guard<std::mutex> lock(m); items.push_back(x); }
};
main: () = {
    g: guarded = ();
    r := g.first()&;
    std::cout << g.size();
    std::cout << r*;
    g.add(1);
    std::cout << r*;
}
)");
    INFO(Catch::rangeToString(views(result)));
    CHECK(has(result, "invalidated-view", 18));
    CHECK(views(result).size() == 1);
}

TEST_CASE("a pointer member, private or public, may point to any member of its own object",
          "[invalidated-view]") {
    const auto source = std::string{R"(#include <iostream>
#include <vector>
class table {
    std::vector<int>* cur = &items;
    std::vector<int> items{1, 2};
    std::vector<int> other{3, 4};
public:
    table() = default;
    table(const table&) = delete;
    void add(int x) { cur->push_back(x); }
    const std::vector<int>& all() const { return items; }
    const std::vector<int>& rest() const { return other; }
};
main: () = {
    t: table = ();
    p := t.all()[0]&;
    q := t.rest()[0]&;
    t.add(1);
    std::cout << q*;
    std::cout << p*;
}
)"};
    const auto closed = translate(source);
    INFO(Catch::rangeToString(views(closed)));
    CHECK(has(closed, "invalidated-view", 19));
    CHECK(has(closed, "invalidated-view", 20));
    CHECK(views(closed).size() == 2);
    auto open = source;
    open.replace(open.find("class table {"), 13, "class table { public:");
    const auto anywhere = translate(open);
    INFO(Catch::rangeToString(views(anywhere)));
    CHECK(has(anywhere, "invalidated-view", 19));
    CHECK(has(anywhere, "invalidated-view", 20));
    CHECK(views(anywhere).size() == 2);
}

TEST_CASE("a change through a public pointer member is of all the object holds", "[invalidated-view]") {
    const auto result = translate(R"(#include <iostream>
#include <vector>
struct pair_view {
    std::vector<int>* p = nullptr;
    std::vector<int>* q = nullptr;
    int count = 0;
    void add(int x) { p->push_back(x); }
    void bump() { ++count; }
};
main: () = {
    v: std::vector<int> = (1, 2);
    w: std::vector<int> = (3, 4);
    h: pair_view = ();
    h.p = v&;
    h.q = w&;
    a := v[0]&;
    b := w[0]&;
    h.bump();
    std::cout << a* << b*;
    h.add(1);
    std::cout << a* << b*;
}
)");
    INFO(Catch::rangeToString(views(result)));
    CHECK(has(result, "invalidated-view", 21));
    CHECK(views(result).size() == 2);
}

TEST_CASE("a const call without a body changes only its object's mutable owners", "[invalidated-view]") {
    const auto result = translate(R"(#include <iostream>
#include <vector>
struct cached {
    std::vector<int> items{1, 2};
    mutable std::vector<int> memo{0};
    int peek() const;
};
struct plain {
    std::vector<int> items{1, 2};
    int peek() const;
};
main: () = {
    c: cached = ();
    r := c.memo[0]&;
    s := c.items[0]&;
    std::cout << c.peek();
    std::cout << r* << s*;
    p: plain = ();
    t := p.items[0]&;
    std::cout << p.peek();
    std::cout << t*;
}
)");
    INFO(Catch::rangeToString(views(result)));
    CHECK(has(result, "invalidated-view", 17));
    REQUIRE(views(result).size() == 1);
    CHECK(views(result).front().find(": r refers into c") != std::string::npos);
}

TEST_CASE("an object holds what its constructor stores", "[invalidated-view]") {
    const auto result = translate(R"(#include <iostream>
#include <span>
#include <vector>
struct adder {
    std::vector<int>& v;
    int count = 0;
    explicit adder(std::vector<int>& x) : v(x) {}
    void add(int n) { v.push_back(n); ++count; }
    void bump() { ++count; }
};
main: () = {
    w: std::vector<int> = (1, 2);
    a: adder = (w);
    w.push_back(1);
    a.bump();
    e := w[0]&;
    a.add(2);
    std::cout << e*;
    t := std::span<int>(w);
    w.push_back(4);
    std::cout << t[0] << w.size();
}
)");
    INFO(Catch::rangeToString(views(result)));
    CHECK(has(result, "invalidated-view", 18));
    CHECK(has(result, "invalidated-view", 21));
    CHECK(views(result).size() == 2);
}

TEST_CASE("a call through a pointer changes only what its prototype lets it", "[invalidated-view]") {
    const auto result = translate(R"(#include <functional>
#include <iostream>
#include <optional>
#include <string_view>
parser: type = {
    public fn: std::function<std::optional<std::string_view>(std::string_view)> = ();
    operator=: (out this) = { }
    operator=: (out this, that) = { fn = that.fn; }
    operator(): (this, s: std::string_view) -> std::optional<std::string_view> = fn(s);
}
main: () = {
    p: parser = ();
    p.fn = :(s: std::string_view) -> std::optional<std::string_view> = s.substr(1);
    both := :(s: std::string_view) -> std::size_t = {
        first := p$(s);
        more := p$(first*);
        return first*.size() + more*.size();
    };
    std::cout << both("abc");
}
)");
    INFO(Catch::rangeToString(views(result)));
    CHECK(views(result).empty());
}

TEST_CASE("a constructor storing a borrow taken by value holds what the argument refers into",
          "[invalidated-view]") {
    const auto result = translate(R"(#include <iostream>
#include <span>
#include <string>
#include <string_view>
#include <vector>
struct sv_holder {
    std::string_view s;
    explicit sv_holder(std::string_view x) : s(x) {}
    char first() const { return s[0]; }
};
struct span_holder {
    std::span<int> s;
    explicit span_holder(std::vector<int>& x) : s(x) {}
    int first() const { return s[0]; }
};
main: () = {
    str: std::string = "a string long enough to live on the heap";
    a: sv_holder = (str);
    str = "x";
    std::cout << a.first();
    w: std::vector<int> = (1, 2);
    b: span_holder = (w);
    w.push_back(3);
    std::cout << b.first();
}
)");
    INFO(Catch::rangeToString(views(result)));
    CHECK(has(result, "invalidated-view", 20));
    CHECK(has(result, "invalidated-view", 24));
    CHECK(views(result).size() == 2);
}

TEST_CASE("a change through a pointer member that may point anywhere may change its own object's members",
          "[invalidated-view]") {
    const auto result = translate(R"(#include <iostream>
#include <vector>
struct table {
    std::vector<int>* p = nullptr;
    int* q = nullptr;
    std::vector<int> items{1, 2};
    void add(int x) { p->push_back(x); }
    void set(int x) { *q = x; }
};
main: () = {
    t: table = ();
    n: int = 0;
    t.q = n&;
    r := t.items[0]&;
    t.set(1);
    std::cout << r*;
    t.p = t.items&;
    t.add(1);
    std::cout << r*;
}
)");
    INFO(Catch::rangeToString(views(result)));
    CHECK(has(result, "invalidated-view", 19));
    CHECK(views(result).size() == 1);
}

TEST_CASE("a constructor or member that inserts a pointer argument into a container member holds it",
          "[invalidated-view]") {
    const auto result = translate(R"(#include <iostream>
#include <vector>
struct ptrs {
    std::vector<int*> ps;
    explicit ptrs(int* p) { ps.push_back(p); }
    void add(int* p) { ps.push_back(p); }
    int& first() const { return *ps[0]; }
};
main: () = {
    v: std::vector<int> = (1, 2);
    c: ptrs = (v[0]&);
    v.push_back(3);
    std::cout << c.first();
    w: std::vector<int> = (1, 2);
    d: ptrs = (w[0]&);
    x: std::vector<int> = (1, 2);
    d.add(x[0]&);
    x.push_back(3);
    std::cout << d.first();
    z: std::vector<int> = (1, 2);
    f: ptrs = (z[0]&);
    z[1] = 3;
    std::cout << f.first();
}
)");
    INFO(Catch::rangeToString(views(result)));
    CHECK(has(result, "invalidated-view", 13));
    CHECK(has(result, "maybe-invalidated-view", 19));
    CHECK(views(result).size() == 2);
}

TEST_CASE("a declaration of a class template specialization holds what its constructor stores",
          "[invalidated-view]") {
    const auto result = translate(R"(#include <iostream>
#include <vector>
template <class T> struct cadder {
    std::vector<T>* v;
    int count = 0;
    explicit cadder(std::vector<T>& x) : v(&x) {}
    void bump() { ++count; }
    void add(T n) { v->push_back(n); }
};
main: () = {
    w: std::vector<int> = (1, 2);
    d: cadder<int> = (w);
    w.push_back(1);
    d.bump();
    e := :cadder<int> = (w);
    w.push_back(1);
    e.bump();
    p := w[0]&;
    d.add(3);
    std::cout << p*;
}
)");
    INFO(Catch::rangeToString(views(result)));
    CHECK(has(result, "invalidated-view", 20));
    CHECK(views(result).size() == 1);
}

TEST_CASE("a message names the local a borrow refers into when the change reaches it through another name",
          "[invalidated-view]") {
    const auto result = translate(R"(box: @struct type = { items: std::vector<int> = (); }
main: () = {
    v: std::vector<int> = (1, 2);
    e := v[0]&;
    p := v&;
    pp := p&;
    pp**.push_back(3);
    std::cout << e*;
    a: box = ();
    a.items.push_back(1);
    r := a.items[0]&;
    a.items.push_back(2);
    std::cout << r*;
    for v do (x) { p*.push_back(x); }
}
)");
    const auto found = views(result);
    INFO(Catch::rangeToString(found));
    REQUIRE(found.size() == 3);
    CHECK(found[0] == "invalidated-view 8: e refers into v, which 'pp**.push_back(3)' on line 7 may invalidate"
          " - take e again after the change, or copy what it refers to before it");
    CHECK(found[1] == "invalidated-view 13: r refers into a.items, which 'a.items.push_back(2)' on line 12 may invalidate"
          " - take r again after the change, or copy what it refers to before it");
    CHECK(found[2].starts_with("range-invalidated 14: 'p*.push_back(x)' changes v, the range"));
}

TEST_CASE("a statement parameter refers to its argument as a reference local does",
          "[invalidated-view]") {
    const auto result = translate(R"(main: () = {
    v: std::vector<int> = (1, 2);
    a := v[0]&;
    (inout w := v) { w.push_back(3); }
    std::cout << a*;
    b := v[0]&;
    (copy w := v) { w.push_back(3); }
    std::cout << b*;
    c := v[0]&;
    (in w := v) { std::cout << w.size(); }
    std::cout << c*;
    d := v[0]&;
    (inout w := v) { (inout u := w) { u.push_back(3); } }
    std::cout << d*;
    (in e := v[0]) { v.push_back(3); std::cout << e; }
    for v do (x) { (inout u := v) u.push_back(x); }
    f := v[0]&;
    (move w := (move v)) { std::cout << w.size(); }
    std::cout << f*;
}
)");
    const auto found = views(result);
    INFO(Catch::rangeToString(found));
    REQUIRE(found.size() == 5);
    CHECK(found[0] == "invalidated-view 5: a refers into v, which 'w.push_back(3)' on line 4 may invalidate"
          " - take a again after the change, or copy what it refers to before it");
    CHECK(found[1] == "invalidated-view 14: d refers into v, which 'u.push_back(3)' on line 13 may invalidate"
          " - take d again after the change, or copy what it refers to before it");
    CHECK(found[2] == "invalidated-view 15: e refers into v, which 'v.push_back(3)' on line 15 may invalidate"
          " - take e again after the change, or copy what it refers to before it");
    CHECK(found[3].starts_with("range-invalidated 16: 'u.push_back(x)' changes v, the range"));
    CHECK(found[4] == "invalidated-view 19: f refers into v, which 'move v' on line 18 moves from - copy what f refers to before the move");
}

TEST_CASE("a local in a Cpp1 body holds what its constructor stores from each argument",
          "[invalidated-view]") {
    const auto result = translate(R"(struct pair_ref {
    std::vector<int>& a;
    std::vector<int>& b;
    pair_ref(std::vector<int>& x, std::vector<int>& y) : a(x), b(y) {}
    void grow_b() { b.push_back(1); }
};
struct second_ref {
    std::vector<int>& b;
    second_ref(std::vector<int>& x, std::vector<int>& y) : b(y) { (void)x; }
    void grow() { b.push_back(1); }
};
void grow_second(std::vector<int>& x, std::vector<int>& y) { pair_ref h(x, y); h.grow_b(); }
void read_second(std::vector<int>& x, std::vector<int>& y) { pair_ref h(x, y); std::cout << h.b.size(); }
void grow_kept(std::vector<int>& x, std::vector<int>& y) { second_ref h(x, y); h.grow(); }
main: () = {
    x: std::vector<int> = (1, 2);
    y: std::vector<int> = (1, 2);
    p := y[0]&;
    grow_second(x, y);
    std::cout << p*;
    q := y[0]&;
    read_second(x, y);
    std::cout << q*;
    r := x[0]&;
    s := y[0]&;
    grow_kept(x, y);
    std::cout << r* << s*;
}
)");
    const auto found = views(result);
    INFO(Catch::rangeToString(found));
    REQUIRE(found.size() == 2);
    CHECK(found[0] == "invalidated-view 20: p refers into y, which 'grow_second(x, y)' on line 19 may invalidate"
          " - take p again after the change, or copy what it refers to before it");
    CHECK(found[1].starts_with("invalidated-view 27: s refers into y, which 'grow_kept(x, y)' on line 26"));
}

TEST_CASE("an owner made or reset from a pointer into an object of the program is owned-borrow",
          "[invalidated-view][clang-diag]") {
    const auto result = translate(R"(main: () -> int = {
    x := 1;
    a: std::unique_ptr<int> = (x&);
    v: std::vector<int> = (1, 2);
    b: std::shared_ptr<int> = (v.data());
    o := new<int>(5);
    c: std::shared_ptr<int> = (o.get());
    q := x&;
    d := std::unique_ptr<int>(q);
    e: std::unique_ptr<int> = ();
    e.reset(x&);
    s: std::string = "a long string that is not in SSO storage";
    std::destroy_at(s&);
    std::free(v.data());
    return 0;
}
)");
    INFO(Catch::rangeToString(all(result)));
    for (const auto line : {3U, 5U, 7U, 9U, 11U, 13U, 14U}) {
        INFO(line);
        CHECK(has(result, "owned-borrow", line));
    }
    CHECK(std::ranges::count(result.diagnostics, std::string{"owned-borrow"}, &cppfrontier::diagnostic::code) == 7);
}

TEST_CASE("an object placed in storage of another type may have its lifetime ended", "[invalidated-view][clang-diag]") {
    const auto result = translate(R"(slot: @struct type = { storage: std::array<std::max_align_t, 8> = (); }
object_at: (inout s: slot) -> *std::string = std::launder(unchecked_cast<*std::string>(s.storage.data()));
main: () -> int = {
    s: slot = ();
    _ = std::construct_at(unchecked_cast<*std::string>(s.storage.data()), "a");
    std::destroy_at(object_at(s));
    _ = s;
    t: std::string = "b";
    std::destroy_at(unchecked_cast<*std::string>(t&));
    v: std::vector<std::max_align_t> = (8);
    p := unchecked_cast<*int>(v.data());
    v.push_back(std::max_align_t());
    return p*;
}
)");
    INFO(Catch::rangeToString(all(result)));
    CHECK(has(result, "owned-borrow", 9));
    CHECK(std::ranges::count(result.diagnostics, std::string{"owned-borrow"}, &cppfrontier::diagnostic::code) == 1);
    CHECK(has(result, "invalidated-view", 13));
}

TEST_CASE("an owner made from a pointer that nothing else owns is not owned-borrow", "[invalidated-view][clang-diag]") {
    const auto result = translate(R"(make: () -> *int = { return new<int>(3).release(); }
f: (p: *int) -> std::unique_ptr<int> = std::unique_ptr<int>(p);
main: () -> int = {
    o := new<int>(5);
    g: std::unique_ptr<int> = (make());
    h: std::unique_ptr<int> = (o.release());
    m := std::malloc(4);
    std::free(m);
    i := f(new<int>(6).release());
    return g* + h* + i*;
}
)");
    INFO(Catch::rangeToString(all(result)));
    CHECK_FALSE(result.has_errors());
}

TEST_CASE("a pointer given to an owner refers into it, and one freed refers to no object",
          "[invalidated-view][clang-diag]") {
    const auto result = translate(R"(make: () -> *int = { return new<int>(3).release(); }
main: () -> int = {
    p := make();
    {
        o: std::unique_ptr<int> = (p);
    }
    q := make();
    u: std::unique_ptr<int> = ();
    u.reset(q);
    u.reset();
    r := make();
    w: std::unique_ptr<int> = (r);
    n := r*;
    m := std::malloc(4);
    std::free(m);
    std::free(m);
    return p* + q* + n;
}
)");
    INFO(Catch::rangeToString(views(result)));
    CHECK(has(result, "invalidated-view", 16));
    CHECK(has(result, "invalidated-view", 17));
    CHECK_FALSE(has(result, "invalidated-view", 13));
    CHECK(views(result).size() == 3);
}

TEST_CASE("a pointer from get() refers into what its owner owns", "[invalidated-view][clang-diag]") {
    const auto result = translate(R"(main: () -> int = {
    x := 1;
    g := x&;
    {
        u := new<int>(2);
        g = u.get();
        x = g*;
    }
    return g*;
}
)");
    INFO(Catch::rangeToString(views(result)));
    CHECK(has(result, "invalidated-view", 9));
    CHECK(views(result).size() == 1);
}

TEST_CASE("an owner rule can be turned off with the default borrow rules", "[invalidated-view][clang-diag]") {
    const auto source = std::string{R"(main: () -> int = {
    x := 1;
    a: std::unique_ptr<int> = (x&);
    return a.release()*;
}
)"};
    CHECK(has(translate(source), "owned-borrow", 3));
    CHECK_FALSE(has(translate(source, {}, {}, false), "owned-borrow", 3));
}

TEST_CASE("an increment and another access of one object in an expression are unsequenced",
          "[invalidated-view][clang-diag]") {
    const auto result = translate(R"(S: @struct type = { x: int = 0; y: int = 0; }
main: () -> int = {
    s: S = ();
    a := s.x++ + s.x++;
    v: std::vector<int> = (1, 2);
    b := v[0]++ + v[0];
    i := 0;
    p := i&;
    c := p*++ + i;
    arr: std::array<int, 2> = (1, 2);
    d := arr[1]-- * arr[1];
    return a + b + c + d;
}
)");
    INFO(Catch::rangeToString(all(result)));
    for (const auto line : {4U, 6U, 9U, 11U}) {
        INFO(line);
        CHECK(has(result, "unsequenced-increment", line));
    }
}

TEST_CASE("an increment of an object and an access of another or a sequenced one is not unsequenced",
          "[invalidated-view][clang-diag]") {
    const auto result = translate(R"(S: @struct type = { x: int = 0; y: int = 0; }
take: (inout n: int, m: int) -> int = n + m;
main: () -> int = {
    s: S = ();
    a := s.x++ + s.y++;
    v: std::vector<int> = (1, 2);
    b := v[0]++ + v[1];
    j := 1;
    c := v[j]++ + v[0];
    i := 0;
    p := i&;
    d := p*++ == 1 && i == 1;
    f := take(s.x, s.x++);
    g := :() -> int = s$.x;() + s.x++;
    h := "(s.x)$" + std::to_string(s.x++);
    std::cout << s.x++ << s.x;
    return a + b + c + d + f + g + h.ssize();
}
)");
    INFO(Catch::rangeToString(all(result)));
    CHECK(std::ranges::none_of(result.diagnostics, [](const auto& issue) { return issue.code == "unsequenced-increment"; }));
}

TEST_CASE("a value thrown outside every try block that refers into a local escapes", "[invalidated-view][escaping-borrow]") {
    const auto result = translate(R"(address: () = {
    x := 1;
    throw(x&);
}
view: () = {
    s: std::string = "a string long enough to live on the heap";
    throw(std::string_view(s));
}
given: (p: *int) = { throw(p); }
caught: () = {
    y := 1;
    try { throw(y&); } catch (q: *int) { std::cout << q*; }
}
copied: () = {
    s: std::string = "a string long enough to live on the heap";
    throw(std::runtime_error(s));
}
main: () = { }
)");
    INFO(Catch::rangeToString(all(result)));
    CHECK(has(result, "escaping-borrow", 3));
    CHECK(has(result, "escaping-borrow", 7));
    REQUIRE(result.diagnostics.size() == 2);
    CHECK(result.diagnostics[0].message ==
          "the thrown value refers into x, which ends with the function - throw a copy of what it refers to");
}

TEST_CASE("a value thrown in a try block that refers into a local declared there escapes to its handlers",
          "[invalidated-view][escaping-borrow]") {
    const auto result = translate(R"(inside: () = {
    try {
        y := 1;
        throw(y&);
    } catch (q: *int) { std::cout << q*; }
}
enclosing: () = {
    try {
        y := 1;
        try { throw(y&); } catch (q: *int) { std::cout << q*; }
    } catch (_: int) { }
}
copied: () = {
    try {
        s: std::string = "a string long enough to live on the heap";
        throw(s);
    } catch (e: std::string) { std::cout << e; }
}
main: () = { }
)");
    INFO(Catch::rangeToString(all(result)));
    CHECK(has(result, "escaping-borrow", 4));
    REQUIRE(result.diagnostics.size() == 1);
    CHECK(result.diagnostics[0].message == "the thrown value refers into y, declared in the enclosing try block, which "
                                           "ends before its handlers run - throw a copy of what it refers to");
}

TEST_CASE("a value made by a Cpp2 aggregate or a Cpp2 function's view parameter refers into its arguments",
          "[invalidated-view][escaping-borrow]") {
    const auto result = translate(R"(view_error: @struct type = { what_: std::string_view = (); }
pv: type = {
    v: std::string_view = ();
    operator=: (out this, x: std::string_view) = { v = x; }
}
pick: (sv: std::string_view) -> std::string_view = sv;
aggregate: () = {
    s: std::string = "a string long enough to live on the heap";
    throw(view_error(s));
}
converted: () -> pv = {
    s: std::string = "a string long enough to live on the heap";
    return pv(s);
}
picked: () -> std::string_view = {
    s: std::string = "a string long enough to live on the heap";
    return pick(s);
}
copied: () -> std::string = {
    s: std::string = "a string long enough to live on the heap";
    return std::string(pick(s));
}
record: @struct type = { name: std::string = (); sv: std::string_view = (); }
named: () -> record = {
    s: std::string = "a string long enough to live on the heap";
    r: record = (s);
    return record(s);
}
viewed: () -> record = {
    s: std::string = "a string long enough to live on the heap";
    return record("a literal", s);
}
main: () = { }
)");
    INFO(Catch::rangeToString(all(result)));
    CHECK(has(result, "escaping-borrow", 9));
    CHECK(has(result, "escaping-borrow", 13));
    CHECK(has(result, "escaping-borrow", 17));
    CHECK(has(result, "escaping-borrow", 31));
    CHECK(result.diagnostics.size() == 4);
}

TEST_CASE("a Cpp1 coroutine's result keeps its reference and borrow arguments", "[invalidated-view][escaping-borrow]") {
    const auto result = translate(R"(#include <generator>
inline std::generator<char> chars(const std::string& s) { for (char c : s) co_yield c; }
inline std::generator<char> view_chars(std::string_view s) { for (char c : s) co_yield c; }
inline std::generator<char> copy_chars(std::string s) { for (char c : s) co_yield c; }
made: () -> std::generator<char> = {
    s: std::string = "a string long enough to live on the heap";
    return chars(s);
}
viewed: () -> std::generator<char> = {
    s: std::string = "a string long enough to live on the heap";
    return view_chars(s);
}
copied: () -> std::generator<char> = {
    s: std::string = "a string long enough to live on the heap";
    return copy_chars(s);
}
main: () = {
    s: std::string = "a string long enough to live on the heap";
    h := view_chars(s);
    s = "x";
    for h do (c) { std::cout << c; }
    k := chars(s);
    s = "y";
    for k do (c) { std::cout << c; }
}
)");
    INFO(Catch::rangeToString(all(result)));
    CHECK(has(result, "escaping-borrow", 7));
    CHECK(has(result, "escaping-borrow", 11));
    // `h` views the string's data; `k`'s frame reads `s` itself when it runs.
    CHECK(has(result, "invalidated-view", 21));
    CHECK(has(result, "invalidated-view", 24));
    CHECK(result.diagnostics.size() == 4);
}

TEST_CASE("any change to what a coroutine's frame reads by reference ends its result", "[invalidated-view]") {
    const auto header = std::filesystem::temp_directory_path() / "cppfrontier-coroutine-test.h";
    std::ofstream{header} << R"(#include <generator>
#include <vector>
inline std::generator<int> ints(const std::vector<int>& v) { for (int x : v) co_yield x; }
inline std::generator<int> upto(const int& n) { for (int i = 0; i < n; ++i) co_yield i; }
)";
    const auto result = translate("#include \"" + header.string() + R"("
inline std::generator<char> chars(const std::string& s) { for (char c : s) co_yield c; }
inline std::generator<char> copy_chars(std::string s) { for (char c : s) co_yield c; }
wrap: (s: std::string) -> std::generator<char> = { return chars(s); }
main: () = {
    s: std::string = "a string long enough to live on the heap";
    k := chars(s);
    s = "y";
    for k do (c) { std::cout << c; }
    for chars(s) do (c) { s.push_back(c); }
    for chars(s) do (c) { std::cout << c << s[0]; }
    c := copy_chars(s);
    s = "z";
    for c do (x) { std::cout << x; }
    w := wrap(s);
    s[0] = 'w';
    for w do (x) { std::cout << x; }
    v: std::vector<int> = (1, 2);
    g := ints(v);
    v[0] = 3;
    for g do (x) { std::cout << x; }
    n: int = 2;
    for upto(n) do (i) { n += i; }
    for upto(n) do (i) { std::cout << i; }
}
)");
    INFO(Catch::rangeToString(all(result)));
    // Before iteration, during it, and through a Cpp2 function or a header's coroutine.
    CHECK(has(result, "invalidated-view", 9));
    CHECK(has(result, "range-invalidated", 10));
    CHECK(has(result, "invalidated-view", 17));
    CHECK(has(result, "invalidated-view", 21));
    CHECK(has(result, "range-invalidated", 23));
    CHECK(result.diagnostics.size() == 5);
    CHECK(result.diagnostics[0].message ==
          "k refers into s, which 's = \"y\"' on line 8 changes - the coroutine that made k reads s when it runs: "
          "take that parameter by value, or do not change s while k lives");
    CHECK(result.diagnostics[1].message ==
          "'s.push_back(c)' changes s, which the coroutine of the enclosing for loop over chars(s) reads - take "
          "that parameter of the coroutine by value, or change s after the loop");
    std::filesystem::remove(header);
}

TEST_CASE("a returned function expression or holder that refers into a local escapes", "[invalidated-view][clang-diag]") {
    const auto result = translate(R"(nested: () -> _ = {
    x: int = 1;
    g := :() -> int = x&$*;
    return :() -> int = g$();
}
held: () -> std::vector<*int> = {
    x: int = 1;
    v: std::vector<*int> = ();
    v.push_back(x&);
    return v;
}
erased: () -> std::vector<std::function<std::size_t()>> = {
    s: std::string = "a string long enough to live on the heap";
    sv: std::string_view = s;
    fs: std::vector<std::function<std::size_t()>> = ();
    fs.push_back(:() -> std::size_t = sv$.size(););
    return fs;
}
main: () = { }
)");
    INFO(Catch::rangeToString(all(result)));
    CHECK(has(result, "escaping-borrow", 4));
    CHECK(has(result, "escaping-borrow", 10));
    CHECK(has(result, "escaping-borrow", 17));
    REQUIRE(result.diagnostics.size() == 3);
    // Only a closure is told to capture a copy.
    const auto hint = std::string{", or capture one ('x$' rather than 'x&$')"};
    CHECK(result.diagnostics[0].message ==
          "the returned value refers into x, which ends with the function - return a copy of what it refers to" + hint);
    CHECK(result.diagnostics[1].message ==
          "the returned value refers into x, which ends with the function - return a copy of what it refers to");
}

TEST_CASE("a function expression that captures a local's address or a view of it and outlives the function is reported",
          "[invalidated-view][clang-diag]") {
    const auto result = translate(R"(direct: () -> std::function<int()> = {
    x: int = 1;
    return :() -> int = x&$*;
}
viewed: () -> std::function<std::size_t()> = {
    s: std::string = "a string long enough to live on the heap";
    sv: std::string_view = s;
    return :() -> std::size_t = sv$.size();
}
box: type = {
    public f: std::function<int()> = ();
    set: (inout this) = {
        x: int = 1;
        f = :() -> int = x&$*;
    }
}
main: () = { }
)");
    INFO(Catch::rangeToString(all(result)));
    CHECK(has(result, "dangling-capture", 3));
    CHECK(has(result, "dangling-capture", 8));
    CHECK(has(result, "dangling-capture", 14));
}

TEST_CASE("a returned value that refers into no local of the function does not escape", "[invalidated-view][clang-diag]") {
    const auto result = translate(R"(by_value: () -> std::function<std::size_t()> = {
    s: std::string = "a string long enough to live on the heap";
    return :() -> std::size_t = s$.size();
}
local: () -> int = {
    x: int = 1;
    f := :() -> int = x&$*;
    return f();
}
param: (sv: std::string_view) -> std::function<std::size_t()> = {
    return :() -> std::size_t = sv$.size();
}
param_ref: (inout x: int) -> std::function<int()> = {
    return :() -> int = x&$*;
}
kept: std::vector<std::unique_ptr<int>> = ();
moved_owner: () -> *int = {
    p := new<int>(1);
    raw := p.get();
    kept.push_back(move p);
    return raw;
}
main: () = { }
)");
    INFO(Catch::rangeToString(all(result)));
    CHECK(result.diagnostics.empty());
}

TEST_CASE("what a handle owns outlives moving the handle, and its ending does not",
          "[invalidated-view][clang-diag]") {
    const auto result = translate(R"(grow: (inout v: std::vector<std::unique_ptr<int>>) = { v.push_back(std::make_unique<int>(3)); }
shrink: (inout v: std::vector<std::unique_ptr<int>>) = { v.pop_back(); }
main: () -> int = {
    v: std::vector<std::unique_ptr<int>> = ();
    v.push_back(std::make_unique<int>(1));
    a := v[0].get();
    v.push_back(std::make_unique<int>(2));
    grow(v);
    pairs: std::vector<std::pair<int, std::unique_ptr<int[]>>> = ();
    pairs.emplace_back(1, std::make_unique<int[]>(2));
    b := pairs[0].second.get();
    pairs.emplace_back(2, std::make_unique<int[]>(2));
    u := std::make_unique<int>(4);
    w := std::make_unique<int>(5);
    c := u.get();
    u.swap(w);
    n := a* + b[0] + c*;
    e := v[0].get();
    shrink(v);
    n += e*;
    f := v[0].get();
    v[0] = std::make_unique<int>(6);
    n += f*;
    g := v[0]&;
    v.push_back(std::make_unique<int>(7));
    return n + g**;
}
)");
    INFO(Catch::rangeToString(views(result)));
    CHECK(has(result, "invalidated-view", 20));
    CHECK(has(result, "invalidated-view", 23));
    CHECK(has(result, "invalidated-view", 26));
    CHECK(views(result).size() == 3);
}

TEST_CASE("an insertion into a sequence moves its handles and ends none of what they own",
          "[invalidated-view][clang-diag]") {
    const auto result = translate(R"(main: () -> int = {
    v: std::vector<std::unique_ptr<int>> = ();
    v.push_back(std::make_unique<int>(1));
    a := v[0].get();
    _ = v.insert(v.begin(), std::make_unique<int>(0));
    _ = v.emplace(v.begin(), std::make_unique<int>(0));
    d: std::deque<std::unique_ptr<int>> = ();
    d.push_back(std::make_unique<int>(1));
    b := d[0].get();
    _ = d.insert(d.begin() + 1, std::make_unique<int>(0));
    n := a* + b*;
    e := v[0]&;
    _ = v.insert(v.begin(), std::make_unique<int>(2));
    n += e**;
    s: std::vector<std::string> = ("a string long enough to live on the heap");
    c := s[0].data();
    _ = s.emplace(s.begin(), "x");
    n += c*;
    f := v[1].get();
    _ = v.erase(v.begin());
    return n + f*;
}
)");
    INFO(Catch::rangeToString(views(result)));
    CHECK(has(result, "invalidated-view", 14));
    CHECK(has(result, "invalidated-view", 18));
    CHECK(has(result, "invalidated-view", 21));
    CHECK(views(result).size() == 3);
}

TEST_CASE("moving an owner of a container moves the container's elements", "[invalidated-view][clang-diag]") {
    const auto result = translate(R"(main: () -> int = {
    o: std::optional<std::vector<int>> = std::vector<int>(3, 7);
    p := o*[0]&;
    w := (move o);
    vv: std::vector<std::vector<int>> = ();
    vv.push_back(std::vector<int>(2, 1));
    q := vv[0][0]&;
    vv.push_back(std::vector<int>(2, 3));
    s: std::vector<int> = (1, 2, 3);
    r := s[0]&;
    t := (move s);
    return p* + q* + r* + w*.ssize() + t.ssize();
}
)");
    INFO(Catch::rangeToString(views(result)));
    CHECK(views(result).size() == 3);
}

TEST_CASE("a view converted from a string refers into the string's data", "[invalidated-view][clang-diag]") {
    const auto result = translate(R"(main: () -> int = {
    s: std::string = "a string long enough to live on the heap";
    sv := std::string_view(s);
    s = "other";
    v: std::vector<std::string_view> = ();
    t: std::string = "a string long enough to live on the heap";
    v.push_back(std::string_view(t));
    t = "other";
    return sv.ssize() + v[0].ssize();
}
)");
    INFO(Catch::rangeToString(views(result)));
    CHECK(has(result, "invalidated-view", 9));
    CHECK(views(result).size() == 2);
}

TEST_CASE("a std::function holds a copy of the closure it is made from", "[invalidated-view][clang-diag]") {
    const auto result = translate(R"(main: () -> int = {
    v: std::vector<int> = (1, 2);
    p := v[0]&;
    g: std::function<int()> = :() -> int = p$*;
    v.push_back(3);
    return g();
}
)");
    INFO(Catch::rangeToString(views(result)));
    CHECK(has(result, "invalidated-view", 6));
    CHECK(warned(result).empty());
}

TEST_CASE("a Cpp2 function's returned value refers into what its return statements return",
          "[invalidated-view][clang-diag]") {
    const auto result = translate(R"(first: (inout v: std::vector<int>) -> *int = {
    if v.empty() { v.push_back(0); }
    return v[0]&;
}
pick: (inout a: std::string, inout b: std::string, left: bool) -> std::string_view = {
    if left { return a; }
    return b;
}
whole: (inout a: std::string) -> std::string_view = a;
main: () -> int = {
    v: std::vector<int> = (1, 2);
    p := first(v);
    v.push_back(4);
    a: std::string = "x";
    b: std::string = "y";
    s := pick(a, b, true);
    b.push_back('z');
    t := whole(a);
    a.push_back('z');
    return p* + s.ssize() + t.ssize();
}
)");
    INFO(Catch::rangeToString(views(result)));
    CHECK(std::ranges::any_of(views(result), [](const std::string& found) { return found.find("20: p refers into v") != std::string::npos; }));
    CHECK(std::ranges::any_of(views(result), [](const std::string& found) { return found.find("20: s may refer into b") != std::string::npos; }));
    CHECK(std::ranges::any_of(views(result), [](const std::string& found) { return found.find("20: t refers into a") != std::string::npos; }));
    CHECK(views(result).size() == 3);
}

TEST_CASE("a constructor whose body is not known keeps a const reference that its class can refer into",
          "[invalidated-view][clang-diag]") {
    const auto result = translate(R"(struct file { struct impl; impl* p; explicit file(const std::string& path); ~file(); int size() const; };
struct words { const char* w; explicit words(const std::string& text); int size() const; };
struct logger { const std::string& name; explicit logger(const std::string& n); int size() const; };
struct pair_file { file::impl* p; pair_file(const std::string& a, const std::string& b); int size() const; };
main: () -> int = {
    s: std::string = "a";
    f: file = (s);
    s.push_back('b');
    n := f.size();
    w: words = (s);
    s.push_back('c');
    n += w.size();
    l: logger = (s);
    s = "d";
    n += l.size();
    p: pair_file = (s, s);
    s.push_back('e');
    return n + p.size() + s.ssize() as int;
}
)");
    INFO(Catch::rangeToString(all(result)));
    CHECK_FALSE(has(result, "invalidated-view", 9));
    CHECK(has(result, "invalidated-view", 12));
    CHECK_FALSE(has(result, "invalidated-view", 18));
}

TEST_CASE("a class whose destructor releases nothing refers into what it was made from",
          "[invalidated-view][clang-diag]") {
    const auto result = translate(R"(struct view {
    int* p;
    explicit view(std::vector<int>& v): p(v.data()) {}
    int& operator*() const { return *p; }
    ~view() {}
};
struct owner {
    int* p;
    explicit owner(int* q): p(q) {}
    owner(owner&& o): p(o.p) { o.p = nullptr; }
    int& operator*() const { return *p; }
    ~owner() { delete p; }
};
inline int* fresh() { return new int(1); }
make: () -> view = {
    v: std::vector<int> = (1, 2);
    w: view = (v);
    _ = v.size();
    return w;
}
main: () -> int = {
    v: std::vector<int> = (1, 2);
    w: view = (v);
    v.push_back(3);
    a: owner = (fresh());
    b: owner = (move a);
    return w* + b* + make()*;
}
)");
    INFO(Catch::rangeToString(all(result)));
    CHECK(has(result, "invalidated-view", 27));
    CHECK(views(result).size() == 1);
    CHECK(has(result, "escaping-borrow", 19));
}

TEST_CASE("functions that call each other are summarized together", "[invalidated-view]") {
    const auto result = translate(R"(expr: type = { public name: std::string_view = (); operator=: (out this) = { } }
parser: type = {
    i: int = 0;
    operator=: (out this) = { }
    a: (inout this) -> std::unique_ptr<expr> = {
        i++;
        if i > 3 { return b(); }
        return std::make_unique<expr>();
    }
    b: (inout this) -> std::unique_ptr<expr> = {
        l := a();
        r := a();
        _ = r;
        return l;
    }
}
wipe: (inout v: std::vector<int>, n: int) = { if n > 0 { wipe(v, n - 1); } else { v.clear(); } }
quiet: (inout v: std::vector<int>, n: int) = { if n > 0 { quiet(v, n - 1); } v[0] = 1; }
pick: (v: std::vector<int>, n: int) -> forward const int = { if n > 0 { return pick(v, n - 1); } return v[0]; }
none: (v: std::vector<int>, n: int) -> *const int = { _ = v; if n > 0 { return none(v, n - 1); } return nullptr; }
fill: (inout o: std::vector<std::string_view>, s: std::string, n: int) = { if n == 0 { o.push_back(s); return; } fill(o, s, n - 1); }
// z is made from y before y, which x calls, is complete.
x: (inout v: std::vector<int>, n: int) = { if n > 5 { y(v, n); } if n > 4 { z(v, n); } if n == 0 { v.clear(); } }
y: (inout v: std::vector<int>, n: int) = { if n > 0 { x(v, n - 1); } }
z: (inout v: std::vector<int>, n: int) = { y(v, n); }
t_wipe: () = { v: std::vector = (1, 2); p := v[0]&; wipe(v, 1); std::cout << p*; }
t_quiet: () = { v: std::vector = (1, 2); p := v[0]&; quiet(v, 1); std::cout << p*; }
t_pick: () = { v: std::vector = (1, 2); p := pick(v, 1)&; v.push_back(1); std::cout << p*; }
t_none: () = { v: std::vector = (1, 2); p := none(v, 1); v.push_back(1); std::cout << (p == nullptr); }
t_fill: () = { o: std::vector<std::string_view> = (); s: std::string = "a"; fill(o, s, 2); s = s + s; std::cout << o[0]; }
t_x: () = { v: std::vector = (1, 2); x(v, 1); std::cout << v.size(); }
t_y: () = { v: std::vector = (1, 2); p := v[0]&; y(v, 1); std::cout << p*; }
t_z: () = { v: std::vector = (1, 2); p := v[0]&; z(v, 1); std::cout << p*; }
)");
    INFO(Catch::rangeToString(views(result)));
    CHECK(warned(result).empty());
    for (const auto line : {26U, 28U, 30U, 32U, 33U}) CHECK(has(result, "invalidated-view", line));
    CHECK(views(result).size() == 5);
}
