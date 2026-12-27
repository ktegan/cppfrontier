#include <catch2/catch_all.hpp>
#include <cppfrontier/translator.hpp>

#include "../support/typed_translation.hpp"

#include <string>
#include <string_view>
#include <vector>

// The invalidated-view check of a borrow by each way it can travel, as in a
// function expression, a holder, a generic function or a trait's function,
// and each way that what it refers to can end.

namespace {

// Whether each line of `source` that declares a `main_...` has a report.
auto reported(const std::string& source, bool traits = false) -> std::vector<bool> {
    auto options = cppfrontier::translation_options{};
    options.check_copied_last_use = false;
    if (traits) options.experiments.enable("trait");
    const auto found = cppfrontier::test::translate_typed(source, options).diagnostics;
    auto result = std::vector<bool>{};
    auto line = std::uint32_t{0};
    for (auto begin = std::size_t{0}; begin < source.size();) {
        const auto end = source.find('\n', begin);
        ++line;
        if (source.compare(begin, 5, "main_") == 0) {
            result.push_back(std::ranges::any_of(found, [&](const auto& issue) { return issue.span.begin.line == line; }));
        }
        begin = end + 1;
    }
    for (const auto& issue : found) {
        INFO(source << issue.span.begin.line << ": " << issue.code << ": " << issue.message);
        CHECK((issue.code == "invalidated-view" || issue.code == "maybe-invalidated-view" || issue.code == "dangling-view" || issue.code == "escaping-borrow"));
    }
    return result;
}

// One way a borrow travels: `call`, with `{}` for a string, makes `f`, which
// `use` reads.
struct way final {
    std::string_view name;
    std::string definitions;
    std::string call;
    std::string use = "f()";
};

auto with(std::string text, std::string_view argument) -> std::string {
    if (const auto at = text.find("{}"); at != std::string::npos) text.replace(at, 2, argument);
    return text;
}

// `f` refers into a temporary, into a string changed since, and into one
// whose scope has ended.
auto check_ways(const std::vector<way>& ways, bool traits = false) -> void {
    for (const auto& each : ways) {
        CAPTURE(each.name);
        const auto source = each.definitions +
            "main_temporary: () = { f := " + with(each.call, "std::string(\"abc\")") + "; std::cout << " + each.use + "; }\n"
            "main_change: () = { s: std::string = \"abc\"; f := " + with(each.call, "s") + "; s = s + s; std::cout << " +
            each.use + "; }\n"
            "main_scope: () = { h: std::vector<decltype(" + with(each.call, "std::string()") + ")> = (); "
            "{ s: std::string = \"abc\"; h.push_back(" + with(each.call, "s") + "); } for h do (f) { std::cout << " +
            each.use + "; } }\n";
        INFO(source);
        CHECK(reported(source, traits) == std::vector{true, true, true});
    }
}

const auto text = std::string{"std::string_view"};
const auto function = std::string{"std::function<() -> std::size_t>"};
const auto closure = std::string{":() -> std::size_t = { return name$.size(); }"};

}

TEST_CASE("a function expression's borrows follow it out of the function that makes it", "[closure-borrows]") {
    check_ways({
        {"a view", "make: (name: " + text + ") -> " + text + " = name;\n", "make({})", "f.size()"},
        {"deduced", "make: (name: " + text + ") -> _ = " + closure + ";\n", "make({})"},
        {"std::function", "make: (name: " + text + ") -> " + function + " = { return " + closure + "; }\n", "make({})"},
        {"a local", "make: (name: " + text + ") -> _ = { g := " + closure + "; return g; }\n", "make({})"},
        {"one in another", "make: (name: " + text + ") -> _ = { g := " + closure +
            "; return :() -> std::size_t = { return g$(); }; }\n", "make({})"},
        {"a part", "make: (name: " + text + ") -> _ = :() -> std::size_t = { return name.substr(1)$.size(); };\n", "make({})"},
        {"through another function", "inner: (name: " + text + ") -> _ = " + closure + ";\nmake: (name: " + text +
            ") -> _ = inner(name);\n", "make({})"},
    });
}

TEST_CASE("a function expression's borrows follow it through templates", "[closure-borrows]") {
    const auto view = text + "({})";
    check_ways({
        {"a view", "make: <T> (name: T) -> T = name;\n", "make(" + view + ")", "f.size()"},
        {"a template", "make: <T> (name: T) -> _ = " + closure + ";\n", "make(" + view + ")"},
        {"a deduced parameter", "make: (name) -> _ = " + closure + ";\n", "make(" + view + ")"},
        {"std::function", "make: (name) -> " + function + " = { return " + closure + "; }\n", "make(" + view + ")"},
        {"a generic body", "make: (name: " + text + ") -> _ = :(x) -> _ = name$.size() + x;\n", "make({})", "f(1u)"},
        {"a pack", "make: (xs...) -> _ = :() -> std::size_t = (0u + ... + xs$.size());\n", "make(" + view + ")"},
        {"one passed on", "id: (g) -> _ = g;\nmake: (name: " + text + ") -> _ = id(" + closure + ");\n", "make({})"},
        {"one composed", "twice: (g) -> _ = :() -> std::size_t = { return g$() + g$(); };\nmake: (name: " + text +
            ") -> _ = twice(" + closure + ");\n", "make({})"},
    });
}

TEST_CASE("a function expression's borrows follow it into holders", "[closure-borrows]") {
    const auto make = "make: (name: " + text + ") -> _ = ";
    check_ways({
        {"a pair", make + "std::make_pair(1, " + closure + ");\n", "make({})", "f.second()"},
        {"an optional", make + "std::make_optional(" + closure + ");\n", "make({})", "f.value()()"},
        {"a unique_ptr", "make: (name: " + text + ") -> std::unique_ptr<" + function + "> = std::make_unique<" + function +
            ">(" + closure + ");\n", "make({})", "f*()"},
        {"a class template", "box: @struct <Fn> type = { g: Fn; }\n" + make + "{ g := " + closure +
            "; return :box<decltype(g)> = (g); }\n", "make({})", "f.g()"},
        {"std::bind_front", "len: (n: " + text + ") -> std::size_t = n.size();\n" + make + "std::bind_front(len, name);\n",
            "make({})"},
        {"a lazy range", "v: std::vector<int> = (1, 2);\n" + make +
            "v | std::views::transform(:(x: int) -> std::size_t = name$.size());\n", "make({})", "f.front()"},
        {"a view in a class", "box: type = { public n: " + text + "; operator=: (out this, x: " + text +
            ") = { n = x; } operator=: (out this, that) = { } }\n", "box({})", "f.n.size()"},
        {"a view in a struct", "box: @struct type = { n: " + text + "; }\n", "box({})", "f.n.size()"},
    });
}

TEST_CASE("a function expression's borrows follow it out of member functions", "[closure-borrows]") {
    const auto owner = std::string{"w: type = { public q: std::string; operator=: (out this, x: std::string) = { q = x; } "
                                   "operator=: (out this, that) = { } "};
    check_ways({
        {"a parameter", "w: type = { operator=: (out this) = { } g: (this, name: " + text + ") -> _ = " + closure + "; }\n",
            "w().g({})"},
        {"a static function's", "w: type = { g: (name: " + text + ") -> _ = " + closure + "; }\n", "w::g({})"},
    });
    // Its object: a temporary, and one whose scope has ended.
    for (const auto& body : {"-> std::string_view = q; }", "-> _ = :() -> std::size_t = { return this.q.size(); }; }",
                             "-> std::function<() -> std::size_t> = { return :() -> std::size_t = { return this.q.size(); }; } }"}) {
        const auto use = std::string{body}.starts_with("-> std::string_view") ? "f.size()" : "f()";
        const auto source = owner + "g: (this) " + body + "\n"
            "main_temporary: () = { f := w(\"abc\").g(); std::cout << " + use + "; }\n"
            "main_scope: () = { h: std::vector<decltype(w(\"\").g())> = (); { s: w = (\"abc\"); h.push_back(s.g()); } "
            "for h do (f) { std::cout << " + use + "; } }\n";
        INFO(source);
        CHECK(reported(source) == std::vector{true, true});
    }
}

TEST_CASE("a function expression's borrows follow it through traits", "[closure-borrows]") {
    const auto body = "g: (this, name: " + text + ") -> " + function + " = { return " + closure + "; }";
    const auto declared = "t: @trait type = { g: (this, name: " + text + ") -> " + function + "; }\n"
        "w: @impl<t> type = { operator=: (out this) = { } " + body + " }\n";
    const auto generic = "make: <X: t> (x: X, name: " + text + ") -> " + function + " = x.g(name);\n";
    check_ways({
        {"an implementation", declared, "w().g({})"},
        {"a constrained call", declared + generic, "make(w(), {})"},
        {"a default", "t: @trait type = { " + body + " }\nw: @impl<t> type = { operator=: (out this) = { } }\n" + generic,
            "make(w(), {})"},
        {"a default's view", "t: @trait type = { g: (this, name: " + text + ") -> " + text + " = name; }\n"
            "w: @impl<t> type = { operator=: (out this) = { } }\nmake: <X: t> (x: X, name: " + text + ") -> " + text +
            " = x.g(name);\n", "make(w(), {})", "f.size()"},
    }, true);
}

TEST_CASE("a container keeps the borrows of an element however its class copies or moves", "[closure-borrows]") {
    const auto constructors = std::vector<std::string>{"", "held(held&&) = default;", "held(held&& that) : v{that.v} {}",
        "held(held&& that) noexcept : v{that.v} {}", "held(const held& that) : v{that.v} {}", "held(held&&);"};
    for (const auto& each : constructors) {
        const auto source = "#include <deque>\n#include <list>\n#include <map>\n#include <optional>\n#include <vector>\n"
            "class held { public: explicit held(std::string_view v) : v{v} {} " + each + " std::string_view v; };\n"
            "main_vector: () = { t: std::string = \"b\"; k: std::vector<held> = (); k.push_back(held(t)); t = t + t; std::cout << k[0].v; }\n"
            "main_insert: () = { t: std::string = \"b\"; k: std::deque<held> = (); k.push_front(held(t)); t = t + t; std::cout << k[0].v; }\n"
            "main_list: () = { t: std::string = \"b\"; k: std::list<held> = (); k.push_back(held(t)); t = t + t; std::cout << k.front().v; }\n"
            "main_map: () = { t: std::string = \"b\"; k: std::map<int, held> = (); _ = k.emplace(1, held(t)); t = t + t; std::cout << k.begin()*.second.v; }\n"
            "main_optional: () = { t: std::string = \"b\"; k: std::optional<held> = (); _ = k.emplace(held(t)); t = t + t; std::cout << k.value().v; }\n";
        INFO(source);
        CHECK(reported(source) == std::vector(5, true));
    }
}

TEST_CASE("a function expression that captures a copy borrows nothing", "[closure-borrows]") {
    for (const auto& copy : {"std::string(name)$", "to_owned(name)$", "name.to_owned()$"}) {
        CAPTURE(copy);
        for (const auto& parameter : {"name: std::string_view", "name: std::string", "name"}) {
            CAPTURE(parameter);
            CHECK(reported("make: (" + std::string{parameter} + ") -> _ = :() -> std::size_t = { return " + copy + ".size(); };\n"
                "main_temporary: () = { f := make(std::string(\"abc\")); std::cout << f(); }\n"
                "main_change: () = { s: std::string = \"abc\"; f := make(s); s = s + s; std::cout << f(); }\n"
                "main_view: () = { s: std::string = \"abc\"; f := make(std::string_view(s)); s = s + s; std::cout << f(); }\n") ==
                std::vector{false, false, false});
        }
    }
}

TEST_CASE("a temporary made to pass an argument ends with the statement", "[closure-borrows]") {
    CHECK(reported("tail: (s: std::string) -> std::string_view = s;\n"
        "address: (name: std::string_view) -> _ = { return :() -> char = name&$*[0]; }\n"
        "main_string: () = { a: std::string_view = tail(\"abc\"); std::cout << a; }\n"
        "main_view: () = { s: std::string = \"abc\"; f := address(s); std::cout << f(); }\n"
        "main_literal: () = { v: std::vector<std::string_view> = (); v.push_back(\"abc\"); std::cout << v[0]; }\n") ==
        std::vector{true, true, false});
}

TEST_CASE("a thread uses what its function captures until it is joined or ends", "[closure-borrows]") {
    const auto s = std::string{"s: std::string = \"a\"; "};
    const auto c = std::string{":() = { std::cout << s&$*; }"};
    const auto t = std::string{"t: std::jthread = (); "};
    const auto headers = std::string{"#include <thread>\n#include <vector>\n"};
    CHECK(reported(headers +
        "main_joined_after: () = { " + t + "{ " + s + "t = std::jthread(" + c + "); } t.join(); }\n"
        "main_never_joined: () = { " + t + "{ " + s + "t = std::jthread(" + c + "); } }\n"
        "main_declared_before: () = { " + t + s + "t = std::jthread(" + c + "); }\n"
        "main_detached: () = { " + s + "std::thread(" + c + ").detach(); }\n"
        "main_detached_later: () = { " + s + "t: std::thread = (" + c + "); t.detach(); }\n"
        "main_returned: () -> std::jthread = { " + s + "return std::jthread(" + c + "); }\n"
        "main_early_exit: (go: bool) = { " + t + s + "if go { t = std::jthread(" + c + "); return; } }\n"
        "main_in_vector: () = { ts: std::vector<std::jthread> = (); { " + s + "ts.emplace_back(" + c + "); } }\n"
        "main_argument: () = { t: std::thread = (); { " + s +
        "t = std::thread(:(p: *const std::string) = { std::cout << p*; }, s&); } t.join(); }\n") == std::vector(9, true));
    CHECK(reported(headers +
        "join_all: (inout ts: std::vector<std::thread>) = { for ts do (inout t) { t.join(); } }\n"
        "main_joined: () = { " + t + "{ " + s + "t = std::jthread(" + c + "); t.join(); } }\n"
        "main_ends_first: () = { " + s + "t: std::jthread = (" + c + "); }\n"
        "main_joined_at_end: () = { " + t + s + "t = std::jthread(" + c + "); t.join(); }\n"
        "main_detached_copy: () = { " + s + "t: std::thread = (:() = { std::cout << s$; }); t.detach(); }\n"
        "main_cleared: () = { ts: std::vector<std::jthread> = (); { " + s + "ts.emplace_back(" + c + "); ts.clear(); } }\n"
        "main_joined_by_another: () = { ts: std::vector<std::thread> = (); { " + s + "ts.emplace_back(" + c +
        "); join_all(ts); } _ = ts; }\n") == std::vector(6, false));
}

TEST_CASE("a future's call uses what it was given until its result is taken", "[closure-borrows]") {
    const auto s = std::string{"s: std::string = \"a\"; "};
    const auto c = std::string{":() -> char = s&$*[0]"};
    const auto v = std::string{"v: std::vector = (1, 2, 3); f := std::async(std::launch::async, :(x: *const int) -> int = x*, v[0]&); "};
    CHECK(reported("#include <future>\n#include <vector>\n"
        "main_after: () = { f: std::future<char> = (); { " + s + "f = std::async(std::launch::async, " + c +
        "); } std::cout << f.get(); }\n"
        "main_never: () = { f: std::future<char> = (); { " + s + "f = std::async(" + c + "); } }\n"
        "main_changed: () = { " + v + "v.push_back(4); std::cout << f.get(); }\n"
        "main_taken: () = { " + v + "std::cout << f.get(); v.push_back(4); }\n"
        "main_ends_first: () = { " + s + "f := std::async(std::launch::async, " + c + "); std::cout << f.get(); }\n") ==
        std::vector{true, true, true, false, false});
}

TEST_CASE("the macros of cpp2borrow.h mark a class that runs what it was given", "[closure-borrows]") {
    CHECK(reported(R"(#include "cpp2borrow.h"
class CPP2_RUNS job {
public:
    template<class F> explicit job(F);
    job(job&&);
    CPP2_FINISHES auto wait() -> void;
    CPP2_FINISHES CPP2_STORES_GLOBAL auto release() -> void;
};

main_never: () = { k: std::vector<job> = (); { t: std::string = "b"; k.push_back(job(:() = { std::cout << t&$*; })); } }
main_released: () = { s: std::string = "a"; j: job = (:() = { std::cout << s&$*; }); j.release(); }
main_waited: () = { s: std::string = "a"; j: job = (:() = { std::cout << s&$*; }); j.wait(); s = "b"; }
)") == std::vector{true, true, false});
}

TEST_CASE("cpp2::runs, cpp2::finishes and cpp2::stores(\"global\") mark a class of one's own", "[closure-borrows]") {
    CHECK(reported(R"(class [[cpp2::runs]] job {
public:
    template<class F> explicit job(F);
    job(job&&);
    [[cpp2::finishes]] auto wait() -> void;
    [[cpp2::finishes, cpp2::stores("global")]] auto release() -> void;
};

main_never: () = { s: std::string = "a"; k: std::vector<job> = (); { t: std::string = "b"; k.push_back(job(:() = { std::cout << t&$*; })); } }
main_released: () = { s: std::string = "a"; j: job = (:() = { std::cout << s&$*; }); j.release(); }
main_waited: () = { k: std::vector<job> = (); s: std::string = "a"; j: job = (:() = { std::cout << s&$*; }); j.wait(); k.push_back((move j)); }
)") == std::vector{true, true, false});
}

TEST_CASE("a statement parameter holds the temporary that its value's access chain begins with", "[closure-borrows]") {
    CHECK(reported(R"(mk: () -> std::string = "abc";
all: () -> std::vector<std::string> = { v: std::vector<std::string> = (); v.push_back(mk()); return v; }
view: (s: std::string) -> std::string_view = s;
closure: (s: std::string) -> _ = :() -> std::size_t = s&$*.size();
main_element: () = { (t := all()[0]) { std::cout << t; } }
main_address: () = { (t := all()[0]&) { std::cout << t*; } }
main_changed: () = { (inout t := all()[0]) { t = "b"; std::cout << t; } }
main_local: () = { s := mk(); (t: std::string_view = s) { std::cout << t; } }
main_view: () = { (t := view(mk())) { std::cout << t; } }
main_closure: () = { (t := closure(mk())) { std::cout << t(); } }
main_made: () = { (t := std::string_view(mk())) { std::cout << t; } }
main_declared: () = { (t: std::string_view = mk()) { std::cout << t; } }
main_change: () = { s := mk(); (t: std::string_view = s) { s = "b"; std::cout << t; } }
)") == std::vector{false, false, false, false, true, true, true, true, true});
}

TEST_CASE("a list's items keep their borrows in the elements they initialize", "[closure-borrows]") {
    const auto item = std::string{"entry: @struct type = { name: std::string_view; n: int; }\n"};
    auto source = item;
    auto expected = std::vector<bool>{};
    const auto add = [&](const std::string& type, const std::string& list, const std::string& use, bool borrows) {
        CAPTURE(type);
        source += "main_change: () = { s: std::string = \"a\"; t: " + type + " = " + list + "; s = \"b\"; std::cout << " + use + "; }\n";
        expected.push_back(borrows);
    };
    add("std::vector<std::string_view>", "(s, s)", "t[0]", true);
    add("std::vector<std::string>", "(s, s)", "t[0]", false);
    add("std::array<std::string_view, 2>", "(s, s)", "t[0]", true);
    add("std::set<std::string_view>", "(s, \"b\")", "t.begin()*", true);
    add("std::initializer_list<std::string_view>", "(s, s)", "t.begin()*", true);
    add("std::vector<entry>", "((s, 1), (s, 2))", "t[0].name", true);
    add("std::vector<std::vector<std::string_view>>", "((s, s), (s, s))", "t[0][0]", true);
    add("std::map<int, std::string_view>", "((1, s), (2, s))", "t.begin()*.second", true);
    add("std::map<std::string_view, int>", "((s, 1), (s, 2))", "t.begin()*.first", true);
    add("std::map<int, std::vector<std::string>>", "((1, (s, s)), (2, (s, s)))", "t.begin()*.second[0]", false);
    source += "main_assigned: () = { t: std::vector<std::string_view> = (); { s: std::string = \"a\"; t = (s, s); } std::cout << t[0]; }\n"
        "main_loop: () = { s: std::string = \"a\"; t: std::vector<std::string_view> = (s, s); for t do (x) { s = \"b\"; std::cout << x; } }\n";
    expected.insert(expected.end(), {true, true});
    CHECK(reported(source) == expected);
}

TEST_CASE("a container that copies a range keeps what its elements refer into", "[closure-borrows]") {
    const auto calls = std::vector<std::pair<std::string, std::string>>{
        {"std::vector<X>", "_ = o.insert(o.end(), t.begin(), t.end())"},
        {"std::deque<X>", "_ = o.insert_range(o.end(), t)"},
        {"std::list<X>", "o.append_range(t)"},
        {"std::set<X>", "o.insert(t.begin(), t.end())"},
        {"std::unordered_set<X>", "o.insert_range(t)"},
        {"std::vector<X>", "o.assign(t.begin(), t.end())"},
        {"std::vector<X>", "o = std::vector<X>(t.begin(), t.end())"},
        {"std::set<X>", "o = std::set<X>(std::from_range, t)"},
    };
    const auto of = [](std::string text, const std::string& element) {
        for (auto at = text.find('X'); at != std::string::npos; at = text.find('X')) text.replace(at, 1, element);
        return text;
    };
    auto source = std::string{};
    auto expected = std::vector<bool>{};
    const auto view = std::string{"std::string_view"};
    for (const auto& [type, call] : calls) {
        const auto views = "t: std::vector<std::string_view> = (s, s); " + of(call, view) + "; } std::cout << o.begin()*; }\n";
        const auto strings = "{ t: std::vector<std::string> = (\"a\", \"b\"); ";
        // Views of a string that ends, and of one that outlives the copy.
        source += "main_ends: () = { o: " + of(type, view) + " = (); { s: std::string = \"a\"; " + views;
        source += "main_outlives: () = { s: std::string = \"a\"; o: " + of(type, view) + " = (); { " + views;
        // Views made from the strings of the range, and copies of those.
        source += "main_made: () = { o: " + of(type, view) + " = (); " + strings + of(call, view) + "; } std::cout << o.begin()*; }\n";
        source += "main_copies: () = { o: " + of(type, "std::string") + " = (); " + strings + of(call, "std::string") +
            "; } std::cout << o.begin()*; }\n";
        expected.insert(expected.end(), {true, false, true, false});
    }
    CHECK(reported(source) == expected);
}

TEST_CASE("a container given a new value keeps none of its borrows", "[closure-borrows]") {
    CHECK(reported(R"(main_clear: () = { s: std::string = "a"; o: std::vector<std::string_view> = (s, s); o.clear(); o.push_back("x"); s = "b"; std::cout << o[0]; }
main_assign: () = { s: std::string = "a"; o: std::vector<std::string_view> = (s, s); o.assign(2u, "x"); s = "b"; std::cout << o[0]; }
main_loop: () = { o: std::vector<std::string_view> = (); n := 0; while n < 2 next n++ { o.clear(); s: std::string = "a"; o.push_back(s); std::cout << o[0]; } }
main_again: () = { s: std::string = "a"; o: std::vector<std::string_view> = (s, s); o.clear(); o.push_back(s); s = "b"; std::cout << o[0]; }
main_branch: () = { s: std::string = "a"; o: std::vector<std::string_view> = (s, s); if s.size() > 3 { o.clear(); } s = "b"; std::cout << o[0]; }
main_part: () = { s: std::string = "a"; o: std::vector<std::vector<std::string_view>> = ((s, s), (s, s)); o[0].clear(); s = "b"; std::cout << o[1][0]; }
)") == std::vector{false, false, false, true, true, true});
}

TEST_CASE("the locals of a loop's body end with each iteration", "[closure-borrows]") {
    const auto source = [](const std::string& loop) {
        return "main_loop: () = { o: std::string_view = \"\"; n := 0; " + loop + " }\n";
    };
    const auto string = std::string{"s: std::string = \"a\"; "};
    CHECK(reported(source("while n < 2 next n++ { " + string + "o = s; } std::cout << o;") +
                   source("while n < 2 next n++ { std::cout << o; " + string + "o = s; }") +
                   source("while true { " + string + "o = s; n++; if n > 2 { break; } } std::cout << o;") +
                   source("while n < 2 next n++ { " + string + "o = s; if n == 1 { continue; } o = \"\"; } std::cout << o;") +
                   source("do { " + string + "o = s; n++; } while o.size() < 2;") +
                   source("for (1, 2) do (_) { for (1, 2) do (_) { " + string + "o = s; } } std::cout << o;") +
                   source("while n < 2 next n++ { " + string + "o = s; std::cout << o; }") +
                   source("while n < 2 next n++ { " + string + "o = s; std::cout << o; o = \"\"; } std::cout << o;")) ==
          std::vector{true, true, true, true, true, true, false, false});
}

TEST_CASE("the locals of a try block end before its handlers run", "[closure-borrows]") {
    CHECK(reported(R"(bad: (n: int) = { if n > 1 { throw(std::runtime_error("x")); } }
main_after: () = { o: std::string_view = ""; try { s: std::string = "a"; o = s; bad(2); o = ""; } catch (e: std::exception) { } std::cout << o; }
main_handler: () = { o: std::string_view = ""; try { s: std::string = "a"; o = s; bad(2); o = ""; } catch (e: std::exception) { std::cout << o; } }
main_inside: () = { o: std::string_view = ""; try { s: std::string = "a"; o = s; bad(2); std::cout << o; } catch (e: std::exception) { std::cout << "x"; } }
main_outside: () = { s: std::string = "a"; o: std::string_view = ""; try { o = s; bad(2); } catch (e: std::exception) { std::cout << o; } }
)") == std::vector{true, true, false, false});
}

TEST_CASE("a statement parameter bound to a new borrow is that borrow", "[closure-borrows]") {
    CHECK(reported(R"(view: (s: std::string) -> std::string_view = s;
main_view: () = { s: std::string = "a"; (v := view(s)) { s = "b"; std::cout << v; } }
main_iterator: () = { v: std::vector<int> = (1, 2); (i := v.begin()) { v.push_back(3); std::cout << i*; } }
main_holder: () = { s: std::string = "a"; (o := std::optional<std::string_view>(s)) { s = "b"; std::cout << o*; } }
main_closure: () = { s: std::string = "a"; w: std::string_view = s; (f := :() -> std::size_t = w$.size()) { s = "b"; std::cout << f(); } }
main_after: () = { s: std::string = "a"; (v := view(s)) { std::cout << v; } s = "b"; }
main_copy: () = { s: std::string = "a"; (o := std::optional<std::string>(s)) { s = "b"; std::cout << o*; } }
)") == std::vector{true, true, true, true, false, false});
}

TEST_CASE("each capture of a Cpp1 lambda is followed on its own", "[closure-borrows]") {
    CHECK(reported(R"(template<class F, class S> auto run(F&& f, S&& s) { return [&] { return f(s); }(); }
template<class F, class S> auto nested(F&& f, S&& s) { auto g = [&] { return f(s); }; return run(g, 0); }
main_run: () = { s: std::string = "a"; v := run(:(s: std::string) -> std::string_view = s, s); std::cout << v; }
main_transform: () = { e: std::expected<std::string, int> = "a"; v := e.transform(:(s: std::string) -> std::string_view = s); std::cout << v*; }
main_error: () = { e: std::expected<int, std::string> = 1; v := e.transform_error(:(s: std::string) -> std::string_view = s); std::cout << v.error(); }
main_and_then: () = { e: std::optional<std::string> = "a"; v := e.and_then(:(s: std::string) -> std::optional<std::string_view> = std::string_view(s)); std::cout << v*; }
main_change: () = { s: std::string = "a"; v := run(:(s: std::string) -> std::string_view = s, s); s = "b"; std::cout << v; }
main_temporary: () = { v := run(:(s: std::string) -> std::string_view = s, std::string("a")); std::cout << v; }
)") == std::vector{false, false, false, false, true, true});
}

TEST_CASE("a function expression that calls itself keeps its captures apart", "[closure-borrows]") {
    CHECK(reported(R"(graph: type = {
    public targets: std::map<std::string, int> = ();
    operator=: (out this) = { }
main_order: (this) -> int = { sorted: std::vector<std::string> = (); visit := :(inout self, n: std::string) -> bool = { if (this&)$*.targets.contains(n) { return self(self, n); } sorted&$*.push_back(n); return true; }; for targets do (entry) { if !visit(visit, entry.first) { return 0; } } return 1; }
main_changed: () = { a: std::vector<int> = (1, 2); b: std::vector<int> = (); f := :(inout self, n: int) = { if n > 0 { self(self, n - 1); } a&$*.push_back(n); std::cout << b&$*.size(); }; p := a[0]&; f(f, 1); std::cout << p*; }
main_other: () = { a: std::vector<int> = (); b: std::vector<int> = (1, 2); f := :(inout self, n: int) = { if n > 0 { self(self, n - 1); } a&$*.push_back(n); std::cout << b&$*.size(); }; p := b[0]&; f(f, 1); std::cout << p*; }
main_any: (inout this) -> int = { t := targets.at("a")&; deps: std::vector<std::string> = (); b := std::ranges::any_of(deps, :(d: std::string) -> bool = (this&)$*.targets.at(d) == 1); std::cout << t*; return b as int; }
}
)") == std::vector{false, true, false, false});
}

TEST_CASE("a guard's borrow in a global ends with the guard", "[closure-borrows]") {
    CHECK(reported(R"(#include <mutex>
inline int* current = nullptr;
struct guard { int* old; explicit guard(int& x) : old(current) { current = &x; } ~guard() { current = old; } };
struct keeps { explicit keeps(int& x) { current = &x; } ~keeps() {} };
template<class T> int with(int& x) { T here(x); return *current; }
main_once: () = { n := 0; o: std::once_flag = (); std::call_once(o, :() = { n&$* = 1; }); std::cout << n; }
main_guard: () = { n := 0; std::cout << with<guard>(n); }
main_keeps: () = { n := 0; std::cout << with<keeps>(n); }
)") == std::vector{false, false, true});
}

TEST_CASE("a smart pointer made from another takes over what it owned", "[closure-borrows]") {
    CHECK(reported(R"(cell: @struct type = { formula: std::shared_ptr<int> = (); }
seen: @struct type = { at: *int; }
make: () -> std::unique_ptr<int> = { n := std::make_unique<int>(1); return n; }
main_member: () = { c: cell = (); c.formula = std::shared_ptr<int>(make()); std::cout << c.formula*; }
main_pointer: () = { n := 0; c: seen = (n&); c.at = make().get(); std::cout << c.at*; }
)") == std::vector{false, true});
}

TEST_CASE("the option view-capture-warnings reports an escaping copy of a caller's view", "[closure-borrows]") {
    const auto source = std::string{R"(kept: std::vector<std::function<() -> std::size_t>> = ();
returned: (name: std::string_view) -> _ = :() -> std::size_t = name$.size();
stored: (name: std::string_view) = { kept.push_back(:() -> std::size_t = name$.size()); }
part: (name: std::string_view) -> _ = { rest := name.substr(1); f := :() -> std::size_t = rest$.size(); return f; }
span: (xs: std::span<const int>) -> _ = :() -> int = xs$[0];
called: (name: std::string_view) -> std::size_t = { f := :() -> std::size_t = name$.size(); return f(); }
viewed: (name: std::string_view) -> std::string_view = { f := :() -> std::string_view = name$; return f(); }
owned: (name: std::string_view) -> _ = :() -> std::size_t = to_owned(name)$.size();
text: (name: std::string) -> _ = :() -> std::size_t = name$.size();
)"};
    auto options = cppfrontier::translation_options{};
    CHECK(cppfrontier::test::translate_typed(source, options).diagnostics.empty());
    options.view_capture_warnings = true;
    auto lines = std::vector<std::uint32_t>{};
    for (const auto& issue : cppfrontier::test::translate_typed(source, options).diagnostics) {
        INFO(issue.message);
        CHECK(issue.code == "view-capture");
        CHECK(issue.severity == cppfrontier::diagnostic_severity::warning);
        lines.push_back(issue.span.begin.line);
    }
    CHECK(lines == std::vector<std::uint32_t>{2, 3, 4, 5});
}
