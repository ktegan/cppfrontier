#include <catch2/catch_all.hpp>
#include <cppfrontier/translator.hpp>

#include "../support/typed_translation.hpp"

#include <algorithm>
#include <string>
#include <vector>

namespace {

// The `escaping-borrow` lines of `source`'s translation with the typed
// checks, with `check_escaping_store` or without it.
auto escapes(const std::string& source, bool enabled = true) -> std::vector<std::uint32_t> {
    auto options = cppfrontier::translation_options{};
    options.check_escaping_store = enabled;
    options.check_copied_last_use = false;
    const auto result = cppfrontier::test::translate_typed(source, options);
    auto found = std::vector<std::uint32_t>{};
    for (const auto& issue : result.diagnostics) {
        INFO(issue.code << ": " << issue.message);
        CHECK(issue.code == "escaping-borrow");
        found.push_back(issue.span.begin.line);
    }
    std::ranges::sort(found);
    return found;
}

// The lines of `source`'s `escaping-borrow` diagnostics that tell to capture a copy.
auto hinted(const std::string& source) -> std::vector<std::uint32_t> {
    const auto result = cppfrontier::test::translate_typed(source, cppfrontier::translation_options{});
    auto found = std::vector<std::uint32_t>{};
    for (const auto& issue : result.diagnostics) {
        if (issue.message.ends_with(", or capture one ('x$' rather than 'x&$')")) found.push_back(issue.span.begin.line);
    }
    std::ranges::sort(found);
    return found;
}

}

TEST_CASE("a borrow of a local stored where it outlives the function escapes", "[escaping-store]") {
    const auto source = std::string{R"(pointers: (inout v: std::vector<*int>) = {
    x: int = 1;
    v.push_back(x&);
}
views: (inout v: std::vector<std::string_view>) = {
    s: std::string = "a string long enough to live on the heap";
    v.push_back(s);
}
closures: (inout v: std::vector<std::function<int()>>) = {
    x: int = 1;
    v.push_back(:() -> int = x&$*;);
}
box: @struct type = { f: std::function<int()>; }
member: (inout b: box) = {
    x: int = 1;
    b.f = :() -> int = x&$*;
}
holder: type = {
    public fs: std::vector<std::function<int()>> = ();
    add: (inout this) = {
        x: int = 1;
        fs.push_back(:() -> int = x&$*;);
    }
}
main: () = { }
)"};
    CHECK(escapes(source) == std::vector<std::uint32_t>{3, 7, 11, 16, 22});
    CHECK(escapes(source, false).empty());
    // Only a stored closure is told to capture a copy.
    CHECK(hinted(source) == std::vector<std::uint32_t>{11, 16, 22});
}

TEST_CASE("a stored function expression is told how to capture a copy", "[escaping-store]") {
    const auto result = cppfrontier::test::translate_typed(R"(calls: std::vector<std::function<() -> std::size_t>> = ();
box: type = {
    limit: std::size_t = 1;
    operator=: (out this) = { }
    connect: (this) = { calls.push_back(:() -> std::size_t = this.limit); }
}
object: () = {
    b: box = ();
    b.connect();
}
view: () = {
    s: std::string = "a string long enough to live on the heap";
    v: std::string_view = s;
    calls.push_back(:() -> std::size_t = v$.size());
}
main: () = { }
)", cppfrontier::translation_options{});
    REQUIRE(result.diagnostics.size() == 2);
    CHECK(result.diagnostics[0].span.begin.line == 9);
    CHECK(result.diagnostics[0].message.ends_with(", or capture one ('this.x$' rather than 'this.x')"));
    CHECK(result.diagnostics[1].span.begin.line == 14);
    CHECK(result.diagnostics[1].message.ends_with(", or capture one ('to_owned(x)$' rather than 'x$')"));
}

TEST_CASE("a borrow stored into a local, a loop parameter's element or from an owner moved out does not escape",
          "[escaping-store]") {
    CHECK(escapes(R"(local: (inout v: std::vector<std::string_view>) = {
    s: std::string = "a string long enough to live on the heap";
    w: std::vector<std::string_view> = ();
    w.push_back(s);
    v.push_back("a literal");
}
elements: () = {
    e: std::string = "a string long enough to live on the heap";
    ve: std::vector<std::string_view> = (std::string_view());
    for ve do (inout x) { x = e; }
}
kept: std::vector<std::unique_ptr<int>> = ();
pointers: std::vector<*int> = ();
moved: () = {
    p := new<int>(1);
    pointers.push_back(p.get());
    kept.push_back(move p);
}
main: () = { }
)").empty());
}

TEST_CASE("a borrow stored where it outlives the function escapes only if it is still there when the function returns",
          "[escaping-store]") {
    const auto source = std::string{R"(last: std::string_view = "";
replaced: (copy s: std::string) = {
    last = s;
    std::cout << last;
    last = "";
}
popped: (inout views: std::vector<std::string_view>, copy s: std::string) = {
    views.push_back(s);
    std::cout << views.back();
    views.pop_back();
}
kept_on_a_path: (copy s: std::string, keep: bool) = {
    last = s;
    if keep { return; }
    last = "";
}
grown: (inout views: std::vector<std::string_view>, copy s: std::string) = {
    views.push_back("a literal");
    views.push_back(s);
}
replaced_conditionally: (copy s: std::string, keep: bool) = {
    last = s;
    if keep { last = ""; }
}
member: type = {
    public cur: std::string_view = ();
    feed: (inout this, copy line: std::string) = {
        cur = line;
        std::cout << cur;
        cur = "";
    }
}
grown_after: (inout views: std::vector<std::string_view>, copy s: std::string) = {
    views.push_back(s);
    views.push_back("a literal");
    _ = views.insert(views.begin(), "another");
}
grown_deque: (inout views: std::deque<std::string_view>, copy s: std::string) = {
    views.push_back(s);
    views.push_front("a literal");
}
cleared: (inout views: std::vector<std::string_view>, copy s: std::string) = {
    views.push_back(s);
    views.clear();
}
main: () = { }
)"};
    CHECK(escapes(source) == std::vector<std::uint32_t>{13, 19, 22, 34, 39});
}

TEST_CASE("a borrow that a capture of an address holds is told to capture a copy wherever it goes",
          "[escaping-store]") {
    const auto source = std::string{R"(add: (inout fs: std::vector<std::function<int()>>, forward f) = { fs.push_back(f); }
stored: (inout fs: std::vector<std::function<int()>>) = {
    x: int = 1;
    add(fs, :() -> int = x&$*;);
}
returned: () -> std::vector<std::function<int()>> = {
    x: int = 1;
    fs: std::vector<std::function<int()>> = ();
    fs.push_back(:() -> int = x&$*;);
    return fs;
}
pointer: (inout fs: std::vector<std::function<int()>>) = {
    x: int = 1;
    p := x&;
    fs.push_back(:() -> int = p$*;);
}
main: () = { }
)"};
    CHECK(escapes(source) == std::vector<std::uint32_t>{4, 10, 15});
    // A capture of a pointer, `p$`, already captures a copy.
    CHECK(hinted(source) == std::vector<std::uint32_t>{4, 10});
}


TEST_CASE("a rule names a member that a class inherits, as a flat container's insert", "[escaping-store]") {
    // libstdc++ declares the flat containers' `insert` in a base; the rules
    // `std::flat_set::insert` and `std::flat_multiset::insert` name it. The
    // moved `w` calls `insert(value_type&&)`.
    CHECK(escapes(R"(#include <flat_set>
views: (inout v: std::flat_set<std::string_view>) = {
    s: std::string = "a string long enough to live on the heap";
    w: std::string_view = s;
    v.insert(w);
}
pointers: (inout m: std::flat_multiset<*int>) = {
    x: int = 1;
    m.insert(x&);
}
main: () = { }
)") == std::vector<std::uint32_t>{5, 9});
}

TEST_CASE("a forwarding parameter of a marked insertion keeps the element made from its argument",
          "[escaping-store]") {
    // `insert(K&&)`, which a `std::string` argument selects, makes a
    // `std::string_view` element of it; `insert_or_assign(k, M&&)` of a map
    // of strings copies the view's data.
    CHECK(escapes(R"(#include <flat_set>
made: (inout v: std::flat_set<std::string_view>) = {
    s: std::string = "a string long enough to live on the heap";
    _ = v.insert(s);
}
converted: (inout v: std::vector<std::string_view>) = {
    s: std::string = "a string long enough to live on the heap";
    v.push_back(std::string_view(s));
}
mapped: (inout m: std::map<int, std::string_view>) = {
    s: std::string = "a string long enough to live on the heap";
    _ = m.insert_or_assign(1, s);
}
copied: (inout m: std::map<int, std::string>) = {
    s: std::string = "a string long enough to live on the heap";
    t: std::string_view = s;
    _ = m.insert_or_assign(1, t);
}
main: () = { }
)") == std::vector<std::uint32_t>{4, 8, 12});
}

TEST_CASE("a Cpp1 body that stores a borrow into a container or a global stores it there", "[escaping-store]") {
    CHECK(escapes(R"(#include <vector>
std::vector<int*> registry;
int* last = nullptr;
int counter = 0;
inline void keep(std::vector<int*>& c, int& x) { c.push_back(&x); }
inline void enroll(int& x) { registry.push_back(&x); }
inline void mark(int& x) { last = &x; }
inline void count(std::vector<int*>& c) { c.push_back(&counter); }
inline void forward_enroll(int& x) { enroll(x); }
contained: (inout c: std::vector<*int>) = {
    x: int = 1;
    keep(c, x);
}
enrolled: () = {
    x: int = 1;
    enroll(x);
}
marked: () = {
    x: int = 1;
    mark(x);
}
counted: (inout c: std::vector<*int>) = {
    count(c);
}
given: (inout x: int) = {
    enroll(x);
}
forwarded: () = {
    x: int = 1;
    forward_enroll(x);
}
main: () = { }
)") == std::vector<std::uint32_t>{12, 16, 20, 30});
}

TEST_CASE("a Cpp1 body's store that the body takes away before it returns is not kept", "[escaping-store]") {
    CHECK(escapes(R"(#include <vector>
std::vector<int*> registry;
int* last = nullptr;
inline void popped(int& x) { registry.push_back(&x); registry.pop_back(); }
inline void reset(int& x) { last = &x; last = nullptr; }
inline void kept(int& x) { registry.clear(); registry.push_back(&x); }
inline void other(int& x, int& y) { last = &x; registry.push_back(&y); registry.pop_back(); }
removed: () = {
    x: int = 1;
    popped(x);
    reset(x);
}
stays: () = {
    x: int = 1;
    kept(x);
}
both: () = {
    x: int = 1;
    y: int = 1;
    other(x, y);
}
main: () = { }
)") == std::vector<std::uint32_t>{15, 20});
}

TEST_CASE("a std::any made from an owner holds a copy of it", "[escaping-store]") {
    CHECK(escapes(R"(#include <any>
copied: () -> std::any = {
    s: std::string = "a string long enough to live on the heap";
    return std::any(s);
}
viewed: () -> std::any = {
    s: std::string = "a string long enough to live on the heap";
    return std::any(std::string_view(s));
}
main: () = { }
)") == std::vector<std::uint32_t>{8});
}

TEST_CASE("an emplacing member keeps the element made from each argument", "[escaping-store]") {
    // Each argument of a pack `Args&&...` is a forwarding parameter.
    CHECK(escapes(R"(#include <set>
appended: (inout v: std::vector<std::string_view>) = {
    s: std::string = "a string long enough to live on the heap";
    v.emplace_back(s);
}
placed: (inout v: std::set<std::string_view>) = {
    s: std::string = "a string long enough to live on the heap";
    _ = v.emplace(s);
}
paired: (inout m: std::map<int, std::string_view>) = {
    s: std::string = "a string long enough to live on the heap";
    _ = m.try_emplace(1, s);
}
copied: (inout v: std::vector<std::string>) = {
    s: std::string = "a string long enough to live on the heap";
    t: std::string_view = s;
    v.emplace_back(t);
}
both: (inout v: std::vector<std::pair<std::string_view, std::string>>) = {
    s: std::string = "a string long enough to live on the heap";
    v.emplace_back("a literal", s);
}
main: () = { }
)") == std::vector<std::uint32_t>{4, 8, 12});
}

TEST_CASE("a std::function that a callee stores holds what its closure refers into", "[escaping-store]") {
    CHECK(escapes(R"(reg: (inout fs: std::vector<std::function<int()>>, f: std::function<int()>) = { fs.push_back(f); }
converted: (inout fs: std::vector<std::function<int()>>) = {
    x: int = 1;
    reg(fs, :() -> int = x&$*;);
}
held: (inout fs: std::vector<std::function<int()>>) = {
    x: int = 1;
    f := :() -> int = x&$*;
    reg(fs, f);
}
moved: (inout fs: std::vector<std::function<int()>>) = {
    x: int = 1;
    g: std::function<int()> = :() -> int = x&$*;
    fs.push_back(move g);
}
copied: (inout fs: std::vector<std::function<int()>>) = {
    x: int = 1;
    reg(fs, :() -> int = x$;);
}
main: () = { }
)") == std::vector<std::uint32_t>{4, 9, 14});
}
