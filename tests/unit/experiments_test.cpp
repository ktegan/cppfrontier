#include <catch2/catch_all.hpp>

#include <cppfrontier/experiments.hpp>
#include <cppfrontier/json.hpp>
#include <cppfrontier/lsp.hpp>
#include <cppfrontier/translator.hpp>
#include "test_support.hpp"
#include "typed_support.hpp"

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <set>
#include <string>

namespace json = cppfrontier::json;

namespace {

// Translates `source` with `experiment` enabled, or none when it is empty.
auto translate(const std::string& source, std::string_view experiment = {})
    -> cppfrontier::translation_result {
    auto options = cppfrontier::translation_options{};
    if (!experiment.empty()) REQUIRE(options.experiments.enable(experiment));
    return cppfrontier::translator{}.translate_source(source, options);
}

// `translate` with the typed checks, which report mixed-sign comparisons.
auto checked(const std::string& source, std::string_view experiment = {}) -> cppfrontier::translation_result {
    auto options = cppfrontier::translation_options{};
    if (!experiment.empty()) REQUIRE(options.experiments.enable(experiment));
    return test_support::translate_checked(source, options);
}

auto contains(const cppfrontier::translation_result& result, std::string_view text) -> bool {
    return result.cpp1.find(text) != std::string::npos;
}

auto has_diagnostic(const cppfrontier::translation_result& result, std::string_view code) -> bool {
    return std::ranges::any_of(result.diagnostics,
                               [&](const auto& diagnostic) { return diagnostic.code == code; });
}

}

TEST_CASE("experiments are registered once with a description and a decision", "[experiments]") {
    auto names = std::set<std::string_view>{};
    for (const auto& value : cppfrontier::all_experiments) {
        CHECK(names.insert(value.name).second);
        CHECK_FALSE(value.description.empty());
        CHECK_FALSE(value.decision.empty());
    }
    auto experiments = cppfrontier::experiment_set{};
    CHECK_FALSE(experiments.enable("no-such-experiment"));
    CHECK_FALSE(experiments.enabled("unsafe"));
    CHECK(experiments.enable("unsafe"));
    CHECK(experiments.enabled("unsafe"));
    CHECK_FALSE(experiments.enabled("defer"));

    auto all = cppfrontier::experiment_set{};
    CHECK(all.enable("all"));
    CHECK(all.enabled("unsafe"));
    CHECK(all.enabled("defer"));

    for (const auto name : cppfrontier::adopted_experiments) {
        CAPTURE(name);
        CHECK(names.count(name) == 0);
        CHECK(experiments.enable(name));
    }
}

TEST_CASE("nonnegative-literal-comparisons accepts unnegated literals of a signed type",
          "[experiments][safety]") {
    const auto source = std::string{
        "f: (s: std::size_t, n: int) -> bool = {\n"
        "    a := s > 0;\n"
        "    b := 0 <= s < 10;\n"
        "    c := n >= 1;\n"
        "    return a && b && c;\n"
        "}\n"};
    const auto standard = checked(source);
    CHECK(has_diagnostic(standard, "mixed-sign-comparison"));

    const auto experiment = checked(source, "nonnegative-literal-comparisons");
    INFO(experiment.cpp1);
    CHECK_FALSE(experiment.has_errors());
    CHECK(contains(experiment, "auto a = cpp2::impl::cmp_greater_literal(s,cpp2::impl::zero);"));
    CHECK(contains(experiment, "[](auto&& _1){ return cpp2::impl::cmp_less_eq_literal(cpp2::impl::zero,_1) && "
                               "cpp2::impl::cmp_less_literal(_1,10); }(s)"));
    CHECK(contains(experiment, "auto c = cpp2::impl::cmp_greater_eq_literal(n,1);"));

    // Other literals and named operands keep the check.
    for (const auto* rejected : {"f: (s: std::size_t, n: int) -> bool = s > n;\n",
                                 "f: (n: int) -> bool = n > 1u;\n",
                                 "f: (n: int) -> bool = n > 0xFFFF'FFFF;\n"}) {
        CAPTURE(rejected);
        CHECK(has_diagnostic(checked(rejected, "nonnegative-literal-comparisons"),
                             "mixed-sign-comparison"));
    }
    const auto hexadecimal = checked("f: (s: std::size_t) -> bool = s > 0x10;\n",
                                       "nonnegative-literal-comparisons");
    CHECK(contains(hexadecimal, "cpp2::impl::cmp_greater_literal(s,0x10)"));
    // cmp_less_literal still rejects a bool operand in the Cpp1 compile.
    const auto boolean = checked("f: (b: bool) -> bool = b < 1;\n",
                                   "nonnegative-literal-comparisons");
    CHECK(contains(boolean, "cpp2::impl::cmp_less_literal(b,1)"));
}

TEST_CASE("nonnegative-literal-comparisons keeps the check of a negative literal",
          "[experiments][safety][hunt]") {
    const auto source = std::string{
        "f: (s: std::size_t) -> bool = s == 0 && s != -1 && !(s is (-1)) && s > 0;\n"};
    const auto experiment = checked(source, "nonnegative-literal-comparisons");
    CHECK(std::ranges::count_if(experiment.diagnostics, [](const auto& diagnostic) {
        return diagnostic.code == "mixed-sign-comparison";
    }) == 2);
    CHECK(experiment.diagnostics.size() == 2);
}

TEST_CASE("nonnegative-literal-comparisons treats a parenthesized literal as the literal",
          "[experiments][safety][hunt]") {
    const auto source = std::string{
        "f: (s: std::size_t) -> bool = s < (3) && ((1)) <= s < (10);\n"};
    const auto standard = checked(source);
    CHECK(std::ranges::count_if(standard.diagnostics, [](const auto& diagnostic) {
        return diagnostic.code == "mixed-sign-comparison" &&
            diagnostic.message.find("write '3u'") != std::string::npos;
    }) == 1);

    const auto experiment = checked(source, "nonnegative-literal-comparisons");
    INFO(experiment.cpp1);
    CHECK_FALSE(experiment.has_errors());
    CHECK(contains(experiment, "cpp2::impl::cmp_less_literal(s,(3))"));
    CHECK(contains(experiment, "[](auto&& _1){ return cpp2::impl::cmp_less_eq_literal(((1)),_1) && "
                               "cpp2::impl::cmp_less_literal(_1,(10)); }(s)"));
    // A parenthesized negation is not a literal.
    CHECK(contains(checked("f: (n: int) -> bool = n > (-1);\n",
                             "nonnegative-literal-comparisons"),
                   "cpp2::impl::cmp_greater(n,(-1))"));
}

TEST_CASE("move-only-to-known-callees passes a last use to in and inout overloads unmoved",
          "[experiments][last-use][hunt]") {
    // The overloads disagree, so the argument stays an lvalue and Cpp1 calls
    // the `inout` one; by default the moved argument calls the `in` one.
    const auto source = std::string{
        "f: (in x: std::string) = { }\n"
        "f: (inout x: std::string) = { }\n"
        "g: (copy s: std::string) = f(s);\n"};
    const auto standard = translate(source);
    REQUIRE_FALSE(standard.has_errors());
    CHECK(contains(standard, "f(CPP2_FORWARD(s))"));
    const auto experiment = translate(source, "move-only-to-known-callees");
    REQUIRE_FALSE(experiment.has_errors());
    CHECK(contains(experiment, "f(s)"));
}

TEST_CASE("move-only-to-known-callees moves call arguments only into known parameters",
          "[experiments][last-use]") {
    const auto source = std::string{
        "by_copy: (copy s: std::string) = { }\n"
        "by_ref: (inout s: std::string) = { }\n"
        "overloaded: (copy s: std::string) = { }\n"
        "overloaded: (inout s: std::string, n: int) = { }\n"
        "a: (copy x: std::string) = by_copy(x);\n"
        "b: (copy x: std::string) = by_ref(x);\n"
        "c: (copy x: std::string) = overloaded(x);\n"
        "d: (copy x: std::string) = std::exchange(x, \"\");\n"
        "e: (copy x: std::string) = x.size();\n"
        "f: (copy x: std::string) -> std::string = x + \"\";\n"
        "g: (copy x: std::string, inout v: std::vector<std::string>) = v.push_back(move x);\n"
        "H: type = { release: (move this) = { } peek: (this) = { } }\n"
        "consume: (move s: std::string) = { }\n"
        "h: (copy x: H) = x.release();\n"
        "i: (copy x: H) = x.peek();\n"
        "j: (copy x: std::string) = x.consume();\n"
        "consume_h: (move h: H) = { }\n"
        "k: (copy x: H) = x.consume_h();\n"};
    // Without the experiment, the last use `by_ref(x)` would move `x` into an
    // `inout` parameter.
    const auto by_ref = translate(source);
    REQUIRE(by_ref.diagnostics.size() == 1);
    CHECK(by_ref.diagnostics.front().code == "inout-last-use");
    auto without_by_ref = source;
    without_by_ref.erase(without_by_ref.find("b: (copy x"),
                         std::string_view{"b: (copy x: std::string) = by_ref(x);\n"}.size());
    const auto standard = translate(without_by_ref);
    REQUIRE_FALSE(standard.has_errors());
    for (const auto* text : {"by_copy(CPP2_FORWARD(x))",
                             "overloaded(CPP2_FORWARD(x))", "std::exchange(x, \"\")",
                             "CPP2_UFCS(size)(CPP2_FORWARD(x))()", "CPP2_FORWARD(x) + \"\""}) {
        CAPTURE(text);
        CHECK(contains(standard, text));
    }

    const auto experiment = translate(source, "move-only-to-known-callees");
    REQUIRE_FALSE(experiment.has_errors());
    for (const auto* text : {"by_copy(CPP2_FORWARD(x))", "by_ref(x)", "overloaded(CPP2_FORWARD(x))",
                             "std::exchange(x, \"\")", "CPP2_UFCS(size)(x)()",
                             "CPP2_FORWARD(x) + \"\"", "(v)(std::move(x))",
                             "CPP2_UFCS(release)(cpp2::move(x))()", "CPP2_UFCS(peek)(x)()",
                             "CPP2_UFCS(consume)(CPP2_FORWARD(x))()", "CPP2_UFCS(consume_h)(cpp2::move(x))()"}) {
        CAPTURE(text);
        CHECK(contains(experiment, text));
    }
}

TEST_CASE("A last use that a local used later may refer to is decided by the local's type, "
          "which owning-last-use must know to own its data", "[experiments][last-use]") {
    const auto prelude = std::string{
        "keep: <T> (x: T) -> T = x;\n"
        "label: @struct type = { name: std::string; id: int; }\n"
        "color: @enum type = { red; green; }\n"
        "bag: <T: type> type = {\n"
        "    public iterator: type == std::vector<T>::const_iterator;\n"
        "    items: std::vector<T> = ();\n"
        "    begin: (this) -> iterator = items.cbegin();\n"
        "}\n"
        "take: (copy s: std::string) = { }\n"
        "take_bag: (copy b: bag<int>) = { }\n"
        "paint: (c: color) = { }\n"};
    const auto check = [&](std::string_view function, std::string_view standard_text,
                           std::string_view experiment_text) {
        CAPTURE(function);
        const auto source = prelude + std::string{function};
        const auto standard = translate(source);
        REQUIRE_FALSE(standard.has_errors());
        CHECK(contains(standard, standard_text));
        const auto experiment = translate(source, "owning-last-use");
        REQUIRE_FALSE(experiment.has_errors());
        CHECK(contains(experiment, experiment_text));
    };
    // `k` is of a template parameter's type, which may refer to `s`.
    check("f: (copy s: std::string) = { k := keep(s); take(s); _ = k; }\n",
          "take(cpp2::impl::last_use_forward<decltype(s), decltype(k)>(s))",
          "take(cpp2::impl::last_use_forward<decltype(s), cpp2::impl::known_owner<decltype(k)>>(s))");
    // A number, a type whose members own their data and a container of strings own theirs.
    check("f: (copy s: std::string) = { n := s.size(); l: label = (s, 1);"
          " names: std::vector<std::string> = (s); take(s); _ = n + l.id + names.ssize(); }\n",
          "take(CPP2_FORWARD(s))", "take(CPP2_FORWARD(s))");
    // A local of unknown type that an unknown callee may take `inout` beside `s`.
    check("f: <W> (copy s: std::string) = { w: W = (); w.add(s); take(s); _ = w; }\n",
          "take(cpp2::impl::last_use_forward<decltype(s), decltype(w)>(s))",
          "take(cpp2::impl::last_use_forward<decltype(s), cpp2::impl::known_owner<decltype(w)>>(s))");
    // A template's member alias may name any type: here an iterator into `b`.
    check("f: () = { b: bag<int> = (); it: bag<int>::iterator = b.begin(); take_bag(b);"
          " _ = it; }\n",
          "take_bag(cpp2::impl::last_use<decltype(it)>(b))",
          "take_bag(cpp2::impl::last_use<cpp2::impl::known_owner<decltype(it)>>(b))");
    // Moving an enumeration copies it, so what is made from it does not refer to it.
    check("f: (copy c: color) = { k := keep(c); paint(c); _ = k; }\n",
          "paint(cpp2::move(c))", "paint(cpp2::move(c))");
}

TEST_CASE("A discard of a name that only a holder uses later keeps its forward",
          "[experiments][last-use][hunt]") {
    const auto source = std::string{
        "keep: <T> (x: T) -> T = x;\n"
        "f: (forward s: std::string) -> _ = { k := keep(s); _ = s; return k; }\n"
        "g: () = { s: std::string = \"a\"; v: std::string_view = s; _ = s; _ = v; }\n"};
    for (const auto* experiment : {"", "owning-last-use"}) {
        CAPTURE(experiment);
        const auto result = translate(source, experiment);
        REQUIRE_FALSE(result.has_errors());
        const auto text = std::string_view{"static_cast<void>(CPP2_FORWARD(s));"};
        const auto first = result.cpp1.find(text);
        REQUIRE(first != std::string::npos);
        CHECK(result.cpp1.find(text, first + 1) != std::string::npos);
    }
}

TEST_CASE("owning-last-use knows the types of named returns, inspects, arithmetic "
          "and closures that capture by value", "[experiments][last-use][hunt]") {
    const auto prelude = std::string{
        "take: (copy s: std::string) = { }\n"
        "take_pair: (copy p: std::pair<int, std::string>) = { }\n"
        "two: (s: std::string) -> (n: int, t: std::string) = { n = 1; t = s; }\n"
        "one: (s: std::string) -> (t: std::string) = { t = s; }\n"
        "keep: <T> (x: T) -> T = x;\n"};
    const auto check = [&](std::string_view function, std::string_view experiment_text) {
        CAPTURE(function);
        const auto source = prelude + std::string{function};
        const auto standard = translate(source);
        REQUIRE_FALSE(standard.has_errors());
        const auto experiment = translate(source, "owning-last-use");
        REQUIRE_FALSE(experiment.has_errors());
        CHECK(contains(experiment, experiment_text));
    };
    // The result struct of named return values that own their data, one
    // named return value's type, and a named return value of the struct.
    check("f: (copy s: std::string) = { r := two(s); take(s); _ = r; }\n",
          "take(CPP2_FORWARD(s))");
    check("f: (copy s: std::string) = { r := one(s); take(s); _ = r; }\n",
          "take(CPP2_FORWARD(s))");
    check("f: (copy s: std::string) = { r := two(s).t; take(s); _ = r; }\n",
          "take(CPP2_FORWARD(s))");
    // An inspect is of its written result type.
    check("f: (copy s: std::string) = { n := inspect s -> int { is \"a\" = 1; is _ = 0; };"
          " take(s); _ = n; }\n",
          "take(CPP2_FORWARD(s))");
    // Built-in operators of numbers give numbers.
    check("f: (copy s: std::string, n: int) = { y := -n * 2 + 1; take(s); _ = y; }\n",
          "take(CPP2_FORWARD(s))");
    // A closure that captures a string by value owns its copy; one that
    // captures its address or a value of unknown type may refer to it.
    check("f: (copy s: std::string) = { g := :() = s$.size(); take(s); _ = g(); }\n",
          "take(CPP2_FORWARD(s))");
    check("f: (copy s: std::string) = { g := :() = s&$*.size(); take(s); _ = g(); }\n",
          "take(s);");
    check("f: (copy s: std::string) = { k := keep(s); g := :() = k$; take(s); _ = g(); }\n",
          "take(cpp2::impl::last_use_forward<decltype(s), cpp2::impl::known_owner<decltype(k)>>(s))");
}

TEST_CASE("owning-last-use leaves a smart pointer to a polymorphic type to the runtime",
          "[experiments][last-use][hunt]") {
    // A pointer to `Base` may point to a `Viewer` that refers to `s`, which
    // `cpp2::impl::owner` decides; a `Named` owns its data.
    const auto source = std::string{
        "Base: @polymorphic_base type = { }\n"
        "Named: type = { n: std::string = ();"
        " operator=: (out this, s: std::string) = { n = s; } }\n"
        "Viewer: type = { this: Base = (); v: std::string_view = ();"
        " operator=: (out this, s: std::string_view) = { Base = (); v = s; } }\n"
        "take: (copy s: std::string) = { }\n"
        "f: (copy s: std::string) = { b: std::unique_ptr<Base> = unique.new<Viewer>(s);"
        " take(s); _ = b; }\n"
        "g: (copy s: std::string) = { p: std::unique_ptr<Named> = unique.new<Named>(s);"
        " take(s); _ = p; }\n"};
    const auto result = translate(source, "owning-last-use");
    REQUIRE_FALSE(result.has_errors());
    CHECK(contains(result,
        "take(cpp2::impl::last_use_forward<decltype(s), cpp2::impl::known_owner<decltype(b)>>(s));"));
    CHECK(contains(result, "take(CPP2_FORWARD(s));"));
}

TEST_CASE("owning-last-use leaves a smart pointer to void to the runtime",
          "[experiments][last-use][hunt]") {
    const auto source = std::string{
        "take: (copy s: std::string) = { }\n"
        "f: (copy s: std::string) = {"
        " p: std::shared_ptr<void> = std::make_shared<std::string_view>(s); take(s); _ = p; }\n"};
    const auto result = translate(source, "owning-last-use");
    REQUIRE_FALSE(result.has_errors());
    CHECK(contains(result,
        "take(cpp2::impl::last_use_forward<decltype(s), cpp2::impl::known_owner<decltype(p)>>(s));"));
}

TEST_CASE("owning-last-use keeps a name stored by a compound assignment, an operator or "
          "through an inout statement parameter", "[experiments][last-use][hunt]") {
    const auto prelude = std::string{
        "take: (copy s: std::string) = { }\n"
        "sink: type = { v: std::vector<std::string_view> = ();"
        " operator<<: (inout this, s: std::string_view) = v.push_back(s); }\n"};
    for (const auto* function : {
             "f: <W> (copy s: std::string) = { w: W = (); w += s; take(s); _ = w; }\n",
             "f: (copy s: std::string) = { w: sink = (); w << s; take(s); _ = w; }\n",
             "f: <W> (copy s: std::string) = { w: W = (); (inout r := w) { r.add(s); }"
             " take(s); _ = w; }\n"}) {
        CAPTURE(function);
        const auto result = translate(prelude + function, "owning-last-use");
        REQUIRE_FALSE(result.has_errors());
        CHECK(contains(result,
            "take(cpp2::impl::last_use_forward<decltype(s), cpp2::impl::known_owner<decltype(w)>>(s));"));
    }
}

TEST_CASE("owning-last-use knows the type of the value the try operator unwraps",
          "[experiments][last-use][hunt]") {
    auto options = cppfrontier::translation_options{};
    REQUIRE(options.experiments.enable("owning-last-use"));
    REQUIRE(options.experiments.enable("try-operator"));
    const auto result = cppfrontier::translator{}.translate_source(
        "sink: (move p: std::unique_ptr<int>) = { }\n"
        "f: (copy o: std::optional<std::unique_ptr<int>>) -> std::optional<int> = {"
        " p := o?; n: int = p*; sink(p); return n; }\n",
        options);
    REQUIRE_FALSE(result.has_errors());
    CHECK(contains(result, "try_hold(CPP2_FORWARD(o))"));
    CHECK(contains(result, "sink(cpp2::move(p))"));
}

TEST_CASE("LSP initialization options enable experiments", "[experiments][lsp]") {
    const auto initialize = [](json::value names) {
        return json::serialize(json::object{{"jsonrpc", "2.0"}, {"id", 1},
            {"method", "initialize"}, {"params", json::object{{"capabilities", json::object{}},
                {"initializationOptions", json::object{{"experiments", std::move(names)}}}}}});
    };
    const auto open = json::serialize(json::object{{"jsonrpc", "2.0"},
        {"method", "textDocument/didOpen"}, {"params", json::object{{"textDocument",
            json::object{{"uri", "file:///s.cpp2"}, {"version", 1},
                         {"text", "f: (s: std::size_t) -> bool = { unsafe { return s > 1u; } }\n"}}}}}});
    const auto diagnostics = [&](cppfrontier::lsp::session& server) {
        const auto replies = server.handle(open);
        REQUIRE(replies.size() == 1);
        return json::parse(replies[0])->find("params")->find("diagnostics")->as_array().size();
    };

    auto standard = cppfrontier::lsp::session{};
    static_cast<void>(standard.handle(initialize(json::array{})));
    CHECK(diagnostics(standard) > 0);

    auto experiment = cppfrontier::lsp::session{};
    static_cast<void>(experiment.handle(initialize(json::array{"unsafe"})));
    CHECK(diagnostics(experiment) == 0);

    auto unknown = cppfrontier::lsp::session{};
    const auto replies = unknown.handle(initialize(json::array{"no-such-experiment"}));
    REQUIRE(replies.size() == 1);
    const auto error = *json::parse(replies[0])->find("error");
    CHECK(error.find("code")->as_number() == -32602);
    CHECK(error.find("message")->as_string().find("no-such-experiment") != std::string::npos);
}

#if CPPFRONTIER_POSIX_PROCESS

TEST_CASE("CLI lists experiments and rejects unknown ones", "[experiments][cli]") {
    const auto run = [](std::string argument) {
        return test_support::run_process({CPPFRONTIER_CLI, std::move(argument), "x.cpp2"},
                                         std::filesystem::temp_directory_path(),
                                         std::chrono::seconds{10});
    };
    const auto listed = run("-experiment=list");
    CHECK(listed.exit_status == 0);
    CHECK(listed.output.starts_with(std::string{cppfrontier::all_experiments.front().name} + "\n"));

    const auto unknown = run("-experiment=no-such-experiment");
    CHECK(unknown.exit_status == 1);
    CHECK(unknown.output == "cppfrontier: error: unknown experiment 'no-such-experiment' "
                            "(try -experiment=list)\n");
}

#endif
