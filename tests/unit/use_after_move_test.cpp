#include <catch2/catch_all.hpp>
#include <cppfrontier/translator.hpp>
#include "test_support.hpp"

#include "../../src/check/runner.hpp"
#include "../../src/scope_model.hpp"
#include "../support/fake_facts.hpp"
#include "../support/typed_translation.hpp"

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <string>
#include <vector>

namespace {

// The translation of `source`, with the typed checks run on Clang's facts of
// it when it translates without errors.
auto translate(const std::string& source, bool enabled = true,
               std::initializer_list<std::string_view> also = {})
    -> cppfrontier::translation_result {
    auto options = cppfrontier::translation_options{};
    options.check_use_after_move = enabled;
    for (const auto other : also) REQUIRE(options.experiments.enable(other));
    return cppfrontier::test::translate_typed(source, options);
}

auto diagnostic_at(const cppfrontier::translation_result& result, std::string_view code,
                   std::uint32_t line) -> const cppfrontier::diagnostic* {
    const auto found = std::find_if(result.diagnostics.begin(), result.diagnostics.end(),
        [&](const auto& issue) { return issue.code == code && issue.span.begin.line == line; });
    return found == result.diagnostics.end() ? nullptr : &*found;
}

auto has_diagnostic(const cppfrontier::translation_result& result, std::string_view code,
                    std::uint32_t line) -> bool {
    return diagnostic_at(result, code, line) != nullptr;
}

auto count_of(const cppfrontier::translation_result& result, std::string_view prefix)
    -> std::size_t {
    return static_cast<std::size_t>(std::count_if(result.diagnostics.begin(),
        result.diagnostics.end(),
        [&](const auto& issue) { return issue.code.starts_with(prefix); }));
}

auto run_program(const std::string& source, std::string_view name) -> std::string {
    const auto translation = translate(source);
    INFO(translation.cpp1);
    for (const auto& issue : translation.diagnostics) INFO(issue.message);
    REQUIRE_FALSE(translation.has_errors());
    const auto compiler = std::string{CPPFRONTIER_GXX};
    if (compiler.empty()) SKIP("g++ is unavailable");
    const auto scratch = test_support::scratch_dir("cppfrontier-use-after-move");
    const auto cpp1_path = scratch / (std::string{name} + ".cpp");
    const auto executable_path = scratch / name;
    test_support::write_file(cpp1_path, translation.cpp1);
    const auto compiled = test_support::run_process({compiler, "-std=c++23", "-I",
        CPPFRONTIER_RUNTIME_INCLUDE, "-o", executable_path.string(), cpp1_path.string()},
        scratch, std::chrono::seconds{120});
    INFO("compiler output: " << compiled.output);
    REQUIRE(compiled.exit_status == 0);
    const auto ran = test_support::run_process({executable_path.string()}, scratch,
                                               std::chrono::seconds{10});
    REQUIRE_FALSE(ran.timed_out);
    REQUIRE(ran.exit_status == 0);
    return ran.output;
}

const auto take = std::string{"#include <string>\ntake: (move s: std::string) = {}\n"};

}

TEST_CASE("a use after an explicit move is diagnosed with the moving line",
          "[use-after-move]") {
    const auto result = translate(take +
        "f: () = {\n"                      // 3
        "    s: std::string = \"a\";\n"    // 4
        "    take(move s);\n"              // 5
        "    take(s);\n"                   // 6
        "    s = \"b\";\n"                 // 7
        "    take(s);\n"                   // 8
        "    t := std::string(\"t\");\n"   // 9
        "    take(move t);\n"              // 10
        "    return;\n"                    // 11
        "}\n"
        "g: () -> std::string = {\n"       // 13
        "    s: std::string = \"a\";\n"    // 14
        "    take(move s);\n"              // 15
        "    return s;\n"                  // 16
        "}\n");
    const auto* first = diagnostic_at(result, "use-after-move", 6);
    REQUIRE(first != nullptr);
    CHECK(first->message == "s was moved on line 5 and is used here");
    CHECK(first->severity == cppfrontier::diagnostic_severity::warning);
    CHECK_FALSE(has_diagnostic(result, "use-after-move", 8));
    CHECK(has_diagnostic(result, "use-after-move", 16));
    CHECK(count_of(result, "use-after") == 2);
}

TEST_CASE("a use after a move in a postcondition with captures is reported where it is written",
          "[use-after-move][contracts][hunt]") {
    for (const auto& [contract, column] : std::vector<std::pair<std::string, std::uint32_t>>{
             {"post(s.ssize()$ ==    3 && \"(s.ssize()$)$\" == s)", 51},
             {"post(b$, \"msg (s)$\")", 20},
             {"post<cpp2::default, b$ && s.empty()>(true)", 31}}) {
        const auto result = translate("f: (copy s: std::string, b: bool)\n    " + contract +
                                      "\n= { _ = (move s); }\n");
        const auto* found = diagnostic_at(result, "use-after-move", 2);
        REQUIRE(found != nullptr);
        CHECK(found->span.begin.column == column);
    }
}

TEST_CASE("typeid is a use after a move, sizeof is not", "[use-after-move]") {
    const auto result = translate(take +
        "f: () = {\n"                            // 3
        "    s: std::string = \"a\";\n"          // 4
        "    take(move s);\n"                    // 5
        "    n := sizeof(s);\n"                  // 6
        "    t := typeid(s).name();\n"           // 7
        "}\n");
    CHECK_FALSE(has_diagnostic(result, "use-after-move", 6));
    CHECK(has_diagnostic(result, "use-after-move", 7));
}

TEST_CASE("reassignment and out arguments end the moved state and the program runs",
          "[use-after-move]") {
    const auto output = run_program(
        "#include <iostream>\n"
        "#include <string>\n"
        "take: (move s: std::string) -> std::string = { return s; }\n"
        "fill: (out s: std::string) = { s = \"three\"; }\n"
        "main: () = {\n"
        "    s: std::string = \"one\";\n"
        "    t := take(move s);\n"
        "    s = \"two\";\n"
        "    std::cout << t << \" \" << s << \"\\n\";\n"
        "    take(move s);\n"
        "    fill(out s);\n"
        "    s = take(move s) + \"!\";\n"
        "    std::cout << s << \"\\n\";\n"
        "}\n",
        "use-after-move-ok");
    CHECK(output == "one two\nthree!\n");
}

TEST_CASE("a move on one branch leaves the name maybe moved", "[use-after-move]") {
    const auto result = translate(take +
        "f: (c: bool) = {\n"                                     // 3
        "    t: std::string = \"t\";\n"                          // 4
        "    if c { take(move t); }\n"                           // 5
        "    take(t);\n"                                         // 6
        "    u: std::string = \"u\";\n"                          // 7
        "    if c { take(move u); } else { take(move u); }\n"    // 8
        "    take(u);\n"                                         // 9
        "    v: std::string = \"v\";\n"                          // 10
        "    if c { take(move v); return; }\n"                   // 11
        "    take(v);\n"                                         // 12
        "    w: std::string = \"w\";\n"                          // 13
        "    if c { take(move w); } else { w = \"x\"; }\n"       // 14
        "    take(w);\n"                                         // 15
        "}\n");
    const auto* maybe = diagnostic_at(result, "use-after-maybe-move", 6);
    REQUIRE(maybe != nullptr);
    CHECK(maybe->message == "t may have been moved on line 5 and is used here");
    CHECK(maybe->severity == cppfrontier::diagnostic_severity::warning);
    const auto* both = diagnostic_at(result, "use-after-move", 9);
    REQUIRE(both != nullptr);
    CHECK(both->message == "u was moved on line 8 and is used here");
    CHECK_FALSE(has_diagnostic(result, "use-after-move", 12));
    CHECK_FALSE(has_diagnostic(result, "use-after-maybe-move", 12));
    CHECK(has_diagnostic(result, "use-after-maybe-move", 15));
}

TEST_CASE("a move inside a loop is diagnosed unless the name is reassigned",
          "[use-after-move]") {
    const auto result = translate(take +
        "f: (c: bool) = {\n"                                           // 3
        "    v: std::string = \"v\";\n"                                // 4
        "    while c { take(move v); }\n"                              // 5
        "    w: std::string = \"w\";\n"                                // 6
        "    while c { take(move w); w = \"\"; }\n"                    // 7
        "    x: std::string = \"x\";\n"                                // 8
        "    while c { if c { take(move x); break; } }\n"              // 9
        "    take(x);\n"                                               // 10
        "    p: std::string = \"p\";\n"                                // 11
        "    for (1, 2) do (i) { take(move p); continue; }\n"          // 12
        "    d: std::string = \"d\";\n"                                // 13
        "    do { take(move d); } while c;\n"                          // 14
        "    e: std::string = \"e\";\n"                                // 15
        "    outer: while c { while c { take(move e); break outer; } }\n"  // 16
        "    take(e);\n"                                               // 17
        "    s: std::string = \"s\";\n"                                // 18
        "    while c { t := std::string(\"t\"); take(move t); }\n"     // 19
        "}\n");
    const auto* loop = diagnostic_at(result, "move-in-loop", 5);
    REQUIRE(loop != nullptr);
    CHECK(loop->message == "v is moved inside a loop and is used moved-from on the next iteration");
    CHECK(loop->span.begin.column == 25);
    CHECK_FALSE(has_diagnostic(result, "move-in-loop", 7));
    CHECK_FALSE(has_diagnostic(result, "move-in-loop", 9));
    CHECK(has_diagnostic(result, "use-after-maybe-move", 10));
    CHECK(has_diagnostic(result, "move-in-loop", 12));
    CHECK(has_diagnostic(result, "move-in-loop", 14));
    CHECK_FALSE(has_diagnostic(result, "move-in-loop", 16));
    CHECK(has_diagnostic(result, "use-after-maybe-move", 17));
    CHECK_FALSE(has_diagnostic(result, "move-in-loop", 19));
    CHECK(count_of(result, "move-in-loop") == 3);
}

TEST_CASE("a break whose defers hold a loop reaches the end of its loop",
          "[use-after-move]") {
    const auto result = translate(take +
        "f: (c: bool) = {\n"                                       // 3
        "    s: std::string = \"s\";\n"                            // 4
        "    while c {\n"                                          // 5
        "        defer { while c { } }\n"                          // 6
        "        take(move s);\n"                                  // 7
        "        break;\n"                                         // 8
        "    }\n"                                                  // 9
        "    take(s);\n"                                           // 10
        "}\n", true, {"defer"});
    CHECK(has_diagnostic(result, "use-after-maybe-move", 10));
}

TEST_CASE("a path that throws out of a loop leaves the loop", "[use-after-move]") {
    const auto result = translate(take +
        "f: (c: bool, move p: std::string) = {\n"     // 3
        "    try {\n"                                 // 4
        "        while c {\n"                         // 5
        "            if c { p = \"b\"; take(move p); }\n"  // 6
        "        }\n"                                 // 7
        "    } catch (_) { }\n"                       // 8
        "    take(move p);\n"                         // 9
        "}\n");
    CHECK(has_diagnostic(result, "use-after-maybe-move", 9));
    CHECK(count_of(result, "move-in-loop") == 0);
}

TEST_CASE("scalars and in parameters are not tracked, other parameters are",
          "[use-after-move]") {
    const auto result = translate(take +
        "f: (move q: std::string, inout r: std::string, in k: std::string, "
        "copy p: *int) = {\n"                   // 3
        "    take(move q);\n"                   // 4
        "    take(q);\n"                        // 5
        "    take(move r);\n"                   // 6
        "    r = \"\";\n"                       // 7
        "    take(r);\n"                        // 8
        "    take(move k);\n"                   // 9
        "    take(k);\n"                        // 10
        "    n := 1;\n"                         // 11
        "    m: int = 2;\n"                     // 12
        "    _ = (move n) + (move m);\n"        // 13
        "    _ = n + m;\n"                      // 14
        "    _ = (move p);\n"                   // 15
        "    _ = p;\n"                          // 16
        "    y: std::string = \"y\";\n"         // 17
        "    take(move y, y);\n"                // 18
        "}\n");
    const auto* parameter = diagnostic_at(result, "use-after-move", 5);
    REQUIRE(parameter != nullptr);
    CHECK(parameter->message == "q was moved on line 4 and is used here");
    const auto* same = diagnostic_at(result, "use-after-move", 18);
    REQUIRE(same != nullptr);
    CHECK(same->message == "y is moved and used again in the same statement");
    CHECK(count_of(result, "use-after") == 2);
    CHECK(count_of(result, "move-in-loop") == 0);
}

TEST_CASE("the analysis changes nothing and nothing is reported with -no-use-after-move",
          "[use-after-move]") {
    const auto faulty = take +
        "f: () = {\n"
        "    s: std::string = \"a\";\n"
        "    take(move s);\n"
        "    take(s);\n"
        "}\n";
    const auto on = translate(faulty);
    CHECK_FALSE(on.has_errors());
    CHECK(has_diagnostic(on, "use-after-move", 6));
    const auto off = translate(faulty, false);
    CHECK(off.diagnostics.empty());
    CHECK(off.cpp1.find("take(CPP2_FORWARD(s));") != std::string::npos);

    const auto correct = take +
        "f: () = {\n"
        "    s: std::string = \"a\";\n"
        "    take(move s);\n"
        "    s = \"b\";\n"
        "    take(s);\n"
        "}\n";
    CHECK(translate(correct, false).cpp1 == translate(correct).cpp1);
}

TEST_CASE("a path that leaves does not reach the code after its statement",
          "[use-after-move]") {
    const auto result = translate(take +
        "g: () = {}\n"                                                  // 3
        "f: (c: bool) = {\n"                                            // 4
        "    s: std::string = \"s\";\n"                                 // 5
        "    try { g(); } catch (e: std::exception) { take(move s); return; }\n"  // 6
        "    take(s);\n"                                                // 7
        "    t: std::string = \"t\";\n"                                 // 8
        "    try { take(move t); } catch (e: std::exception) { }\n"    // 9
        "    take(t);\n"                                                // 10
        "}\n");
    CHECK_FALSE(has_diagnostic(result, "use-after-maybe-move", 7));
    CHECK(has_diagnostic(result, "use-after-maybe-move", 10));
    CHECK(count_of(result, "use-after") == 1);
}

TEST_CASE("a loop is analyzed again from the state of its next iteration",
          "[use-after-move]") {
    const auto result = translate(take +
        "make: () -> std::string = \"m\";\n"                            // 3
        "f: (c: bool) = {\n"                                            // 4
        "    s: std::string = \"s\";\n"                                 // 5
        "    while c { s = make(); take(move s); }\n"                   // 6
        "    t: std::string = \"t\";\n"                                 // 7
        "    take(move t);\n"                                           // 8
        "    do { t = make(); } while c;\n"                             // 9
        "    take(t);\n"                                                // 10
        "    u: std::string = \"u\";\n"                                 // 11
        "    while c { take(move u); }\n"                               // 12
        "    take(u);\n"                                                // 13
        "    take(u);\n"                                                // 14
        "    v: std::string = \"v\";\n"                                 // 15
        "    while c { take(v); if c { take(move v); continue; } }\n"   // 16
        "}\n");
    CHECK_FALSE(has_diagnostic(result, "move-in-loop", 6));
    CHECK_FALSE(has_diagnostic(result, "use-after-maybe-move", 10));
    CHECK(has_diagnostic(result, "move-in-loop", 12));
    // A move is reported once, at the first mention after it: the next iteration's.
    CHECK_FALSE(has_diagnostic(result, "use-after-maybe-move", 13));
    CHECK(has_diagnostic(result, "move-in-loop", 16));
    CHECK(count_of(result, "move-in-loop") == 2);
    CHECK(count_of(result, "use-after") == 0);
}

TEST_CASE("a moved-from name is reported once per move", "[use-after-move]") {
    const auto result = translate(take +
        "f: (c: bool) = {\n"                  // 3
        "    s: std::string = \"s\";\n"       // 4
        "    take(move s);\n"                 // 5
        "    take(s);\n"                      // 6
        "    take(s);\n"                      // 7
        "    s.clear();\n"                    // 8
        "    s = \"t\";\n"                    // 9
        "    take(move s);\n"                 // 10
        "    _ = s.size();\n"                 // 11
        "}\n");
    CHECK(has_diagnostic(result, "use-after-move", 6));
    CHECK(has_diagnostic(result, "use-after-move", 11));
    CHECK(count_of(result, "use-after") == 2);
}

TEST_CASE("a defer body runs where a path leaves its block", "[use-after-move]") {
    const auto result = translate(take +
        "#include <iostream>\n"                                         // 3
        "f: (c: bool) = {\n"                                            // 4
        "    s: std::string = \"s\";\n"                                 // 5
        "    defer take(move s);\n"                                     // 6
        "    std::cout << s;\n"                                         // 7
        "    if c { return; }\n"                                        // 8
        "    t: std::string = \"t\";\n"                                 // 9
        "    defer std::cout << t;\n"                                   // 10
        "    while c { u: std::string = \"u\"; defer std::cout << u; take(move u); break; }\n"  // 11
        "    take(move t);\n"                                           // 12
        "}\n", true, {"defer"});
    CHECK_FALSE(has_diagnostic(result, "use-after-move", 7));
    const auto* deferred = diagnostic_at(result, "use-after-move", 10);
    REQUIRE(deferred != nullptr);
    CHECK(deferred->message == "t was moved on line 12 and is used here");
    CHECK(has_diagnostic(result, "use-after-move", 11));
    CHECK(count_of(result, "use-after") == 2);
}

TEST_CASE("each move of a name in one statement is counted", "[use-after-move]") {
    const auto result = translate(take +
        "size: (move s: std::string) -> int = s.ssize();\n"                 // 3
        "f: () = {\n"                                                       // 4
        "    s: std::string = \"s\";\n"                                     // 5
        "    n := size(move s) + size(move s);\n"                           // 6
        "    t: std::string = \"t\";\n"                                     // 7
        "    (copy a := size(move t), copy b := size(move t)) { _ = a + b; }\n"  // 8
        "}\n");
    const auto* twice = diagnostic_at(result, "use-after-move", 6);
    REQUIRE(twice != nullptr);
    CHECK(twice->message == "s is moved and used again in the same statement");
    const auto* parameters = diagnostic_at(result, "use-after-move", 8);
    REQUIRE(parameters != nullptr);
    CHECK(parameters->message == "t was moved on line 8 and is used here");
    CHECK(count_of(result, "use-after") == 2);
}

TEST_CASE("move xs... moves each element of a pack", "[use-after-move][hunt]") {
    const auto result = translate(
        "#include <string>\n"                                               // 1
        "sink: (move xs...: std::string) = { }\n"                           // 2
        "look: (xs...: std::string) = { }\n"                                // 3
        "f: (copy xs...: std::string) = {\n"                                // 4
        "    sink(move xs...);\n"                                           // 5
        "    look(xs...);\n"                                                // 6
        "}\n"
        "g: (flag: bool, copy xs...: std::string) = {\n"                    // 8
        "    if flag { sink(move xs...); }\n"                               // 9
        "    look(xs...);\n"                                                // 10
        "}\n"
        "h: (copy xs...: std::string) = look(move xs..., xs...);\n"         // 12
        // A pack's function is a template, which is checked as instantiated.
        "main: () = {\n"
        "    s: std::string = \"s\";\n"
        "    f(s, s);\n"
        "    g(true, s);\n"
        "    h(s);\n"
        "}\n");
    CHECK(has_diagnostic(result, "use-after-move", 6));
    CHECK(has_diagnostic(result, "use-after-maybe-move", 10));
    CHECK(has_diagnostic(result, "use-after-move", 12));
    CHECK(count_of(result, "use-after") == 3);
}

TEST_CASE("every binding form is followed", "[use-after-move]") {
    const auto result = translate(take +
        "#include <vector>\n"                                               // 3
        "f: (v: std::vector<std::string>) = {\n"                            // 4
        "    (copy s: std::string = \"a\") { take(move s); take(s); }\n"    // 5
        "    for v do (copy s) { take(move s); take(s); }\n"                // 6
        "    (a, b) := :std::pair<std::string, std::string> = (\"x\", \"y\");\n"  // 7
        "    take(move a);\n"                                               // 8
        "    take(a);\n"                                                    // 9
        "    take(b);\n"                                                    // 10
        "    try { } catch (e: std::string) { take(move e); take(e); }\n"   // 11
        "}\n", true);
    CHECK(has_diagnostic(result, "use-after-move", 5));
    CHECK(has_diagnostic(result, "use-after-move", 6));
    CHECK(has_diagnostic(result, "use-after-move", 9));
    CHECK(count_of(result, "use-after") == 3);
}

TEST_CASE("a loop nest is analyzed in time linear in its depth",
          "[use-after-move][review][scaling]") {
    // Four times the depth takes about four times as long; a quadratic pass takes 16.
    const auto run = [](int depth) {
        auto source = take + "f: (n: int) = {\n    s: std::string = \"a\";\n";
        for (auto level = 0; level < depth; ++level) source += "while n > 0 {\n";
        source += "take(move s);\ns = \"b\";\n";
        for (auto level = 0; level < depth; ++level) source += "}\n";
        source += "}\n";
        return [source = std::move(source)] { CHECK(translate(source).diagnostics.empty()); };
    };
    const auto [small, large] = test_support::least_seconds(run(10), run(40));
    INFO(small << " s for depth 10, " << large << " s for depth 40");
    CHECK(large < 8 * small);
}

TEST_CASE("only a name whose type is not a scalar is followed",
          "[use-after-move][review]") {
    const auto result = translate(take +
        "#include <tuple>\n"                                                  // 3
        "ti: (move v: int) = { }\n"                                           // 4
        "main: (args) = {\n"                                                  // 5
        "    n := args.ssize();\n"                                            // 6
        "    b := n + 1;\n"                                                   // 7
        "    ti(move b); _ = b;\n"                                            // 8
        "    (copy d := n) { ti(move d); _ = d; }\n"                          // 9
        "    (p, q) := :std::tuple<int, std::string> = (n, \"x\");\n"         // 10
        "    ti(move p); _ = p;\n"                                            // 11
        "    take(move q); _ = q;\n"                                          // 12
        "    s := :std::string = \"s\";\n"                                    // 13
        "    t := s;\n"                                                       // 14
        "    take(move t); _ = t;\n"                                          // 15
        "}\n", true);
    CHECK(has_diagnostic(result, "use-after-move", 12));
    CHECK(has_diagnostic(result, "use-after-move", 15));
    CHECK(count_of(result, "use-after") == 2);
}

TEST_CASE("a local at the end of a long chain of deduced copies is followed",
          "[use-after-move][hunt]") {
    auto source = take + "f: () = {\n    y0: std::string = \"a\";\n";  // 3, 4
    for (auto index = 1; index <= 40; ++index) {                     // 5 to 44
        source += "    y" + std::to_string(index) + " := y" + std::to_string(index - 1) + ";\n";
    }
    const auto result = translate(source + "    take(move y40); _ = y40;\n}\n");  // 45
    CHECK(has_diagnostic(result, "use-after-move", 45));
    CHECK(count_of(result, "use-after") == 1);
}

TEST_CASE("inspect alternatives are exclusive paths", "[use-after-move][review]") {
    const auto result = translate(take +
        "f: (n: int) -> int = {\n"                                                   // 3
        "    s: std::string = \"a\";\n"                                              // 4
        "    return inspect n -> int { is 1 = take2(move s); is _ = s.ssize(); };\n" // 5
        "}\n"
        "g: (n: int) -> int = {\n"                                                   // 7
        "    s: std::string = \"a\";\n"                                              // 8
        "    _ = inspect n -> int { is 1 = take2(move s); is _ = 0; };\n"            // 9
        "    return s.ssize();\n"                                                    // 10
        "}\n"
        "take2: (move s: std::string) -> int = 0;\n");
    CHECK_FALSE(has_diagnostic(result, "use-after-move", 5));
    const auto* maybe = diagnostic_at(result, "use-after-maybe-move", 10);
    REQUIRE(maybe != nullptr);
    CHECK(maybe->message == "s may have been moved on line 9 and is used here");
    CHECK(count_of(result, "use-after") == 1);
}

TEST_CASE("a move in a loop is reported once, at its next iteration",
          "[use-after-move][review]") {
    const auto result = translate(take +
        "#include <iostream>\n"                                    // 3
        "f: (n: int) = {\n"                                        // 4
        "    s: std::string = \"a\";\n"                            // 5
        "    i := 0;\n"                                            // 6
        "    while i < n next std::cout << s {\n"                  // 7
        "        take(move s);\n"                                  // 8
        "        i++;\n"                                           // 9
        "    }\n"
        "}\n"
        "g: (v: std::vector<int>) = {\n"                           // 12
        "    s: std::string = \"a\";\n"                            // 13
        "    for v do (x) { if x > 0 { take(move s); } }\n"        // 14
        "    std::cout << s;\n"                                    // 15
        "}\n");
    CHECK(count_of(result, "use-after") + count_of(result, "move-in-loop") == 2);
    CHECK((has_diagnostic(result, "use-after-move", 7) ||
           has_diagnostic(result, "move-in-loop", 7)));
    CHECK(has_diagnostic(result, "move-in-loop", 14));
}

TEST_CASE("returning reads the named return values", "[use-after-move][review]") {
    const auto result = translate(take +
        "f: () -> (r: std::string) = {\n"           // 3
        "    r = \"a\";\n"                          // 4
        "    take(move r);\n"                       // 5
        "    return;\n"                             // 6
        "}\n"
        "g: () -> (r: std::string) = {\n"           // 8
        "    r = \"a\";\n"                          // 9
        "    take(move r);\n"                       // 10
        "}\n"                                       // 11
        "h: () -> (r: std::string) = {\n"           // 12
        "    r = \"a\";\n"                          // 13
        "    take(move r);\n"                       // 14
        "    r = \"b\";\n"                          // 15
        "}\n");
    const auto* bare = diagnostic_at(result, "use-after-move", 6);
    REQUIRE(bare != nullptr);
    CHECK(bare->message == "r was moved on line 5 and is used here");
    CHECK(has_diagnostic(result, "use-after-move", 11));
    CHECK(count_of(result, "use-after") == 2);
}

TEST_CASE("the early return of a hoisted try operator is a path",
          "[use-after-move][try-operator][review]") {
    const auto result = translate(take +
        "#include <iostream>\n"                                          // 3
        "#include <optional>\n"                                          // 4
        "f: (o: std::optional<int>) -> std::optional<int> = {\n"         // 5
        "    s: std::string = \"a\";\n"                                  // 6
        "    defer std::cout << s;\n"                                    // 7
        "    take(move s);\n"                                            // 8
        "    y := o?;\n"                                                 // 9
        "    s = \"b\";\n"                                               // 10
        "    return y;\n"                                                // 11
        "}\n"
        "g: (o: std::optional<int>) -> std::optional<int> = {\n"         // 13
        "    s: std::string = \"a\";\n"                                  // 14
        "    defer std::cout << s;\n"                                    // 15
        "    y := take2(move s, o?);\n"                                  // 16
        "    s = \"b\";\n"                                               // 17
        "    return y;\n"                                                // 18
        "}\n"
        "take2: (move s: std::string, v: int) -> int = v;\n",
        true, {"try-operator", "defer"});
    // The defer runs on the early return of `o?`, after the move.
    CHECK(has_diagnostic(result, "use-after-move", 7));
    // `o?` is evaluated before the call that moves `s`.
    CHECK_FALSE(has_diagnostic(result, "use-after-move", 15));
    CHECK(count_of(result, "use-after") == 1);
}

TEST_CASE("a handler starts from every state its try block may throw from",
          "[use-after-move][review]") {
    const auto result = translate(take +
        "#include <iostream>\n"                                    // 3
        "f: () = {\n"                                              // 4
        "    s: std::string = \"a\";\n"                            // 5
        "    try {\n"                                              // 6
        "        take(move s);\n"                                  // 7
        "        s = \"b\";\n"                                     // 8
        "    } catch (e: std::string) {\n"                         // 9
        "        std::cout << s;\n"                                // 10
        "    }\n"
        "}\n"
        "g: () = {\n"                                              // 13
        "    s: std::string = \"a\";\n"                            // 14
        "    try {\n"                                              // 15
        "        take(move s);\n"                                  // 16
        "    } catch (e: std::string) {\n"                         // 17
        "        s = \"c\";\n"                                     // 18
        "    }\n"
        "    std::cout << s;\n"                                    // 20
        "}\n");
    CHECK(has_diagnostic(result, "use-after-maybe-move", 10));
    CHECK(has_diagnostic(result, "use-after-maybe-move", 20));
    CHECK(count_of(result, "use-after") == 2);
}

TEST_CASE("a postcondition reads a moved parameter at every return",
          "[use-after-move][hunt]") {
    const auto result = translate(
        "g: (move s: std::string) = { }\n"
        "f: (move s: std::string, b: bool)\n"
        "    post(s.empty())\n"
        "= { if b { g(move s); return; } }\n"
        "h: (move s: std::string) -> std::string post(s.empty()) = { return (move s); }\n"
        "k: (move s: std::string) post(s$.empty()) = { g(move s); }\n"
        "m: (move s: std::string) post(s.empty()) = { g(move s); s = \"a\"; }\n");
    const auto* moved = diagnostic_at(result, "use-after-move", 3);
    REQUIRE(moved != nullptr);
    CHECK(moved->span.begin.column == 10);
    CHECK(has_diagnostic(result, "use-after-move", 5));
    CHECK(count_of(result, "use-after") == 2);
}

TEST_CASE("a moved name is reported at its mention, also in a loop's condition or next clause",
          "[use-after-move][hunt]") {
    const auto result = translate(
        "look: (s: std::string) -> bool = true;\n"
        "f: (move s: std::string, move t: std::string) = {\n"
        "    (copy i := 0) do {\n"
        "        i++;\n"
        "        if i == 2 { _ = (move s); continue; }\n"
        "    } while i < 3 && look(s);\n"
        "    (copy j := 0) while j < 3 next _ = look(t) { _ = (move t); j++; }\n"
        "}\n");
    const auto* maybe = diagnostic_at(result, "use-after-maybe-move", 6);
    REQUIRE(maybe != nullptr);
    CHECK(maybe->span.begin.column == 27);
    CHECK(maybe->message == "s may have been moved on line 5 and is used here");
    const auto* moved = diagnostic_at(result, "use-after-move", 7);
    REQUIRE(moved != nullptr);
    CHECK(moved->span.begin.column == 45);
    CHECK(count_of(result, "use-after") == 2);
}

TEST_CASE("a moved name is reported at its mention in a capture or an interpolation",
          "[use-after-move][hunt]") {
    const auto result = translate(
        "f: (copy s: std::string) = { std::cout << s; }\n"
        "g: (move a: std::string, move b: std::string) = {\n"
        "    f(move a);\n"
        "    l := :() = { std::cout << a$; };\n"
        "    f(move b);\n"
        "    std::cout << \"(b)$\";\n"
        "}\n");
    const auto* captured = diagnostic_at(result, "use-after-move", 4);
    REQUIRE(captured != nullptr);
    CHECK(captured->span.begin.column == 31);
    const auto* interpolated = diagnostic_at(result, "use-after-move", 6);
    REQUIRE(interpolated != nullptr);
    CHECK(interpolated->span.begin.column == 20);
}

TEST_CASE("a let-else name or a condition binding reads the local it refers into",
          "[use-after-move][let-else][condition-bindings][hunt]") {
    const auto result = translate(
        "V: type == std::variant<int, std::string>;\n"                            // 1
        "take: (move v: V) -> int = 0;\n"                                         // 2
        "f: (copy v: V) = {\n"                                                    // 3
        "    n := v as std::string else { return; }\n"                            // 4
        "    _ = take(move v);\n"                                                 // 5
        "    std::cout << n;\n"                                                   // 6
        "}\n"
        "g: (copy v: V, b: bool) = {\n"                                           // 8
        "    if v is std::string as n {\n"                                        // 9
        "        if b { _ = take(move v); }\n"                                    // 10
        "        std::cout << n;\n"                                               // 11
        "    }\n"
        "}\n"
        "h: (copy v: V) = {\n"                                                    // 14
        "    n := v as std::string else { return; }\n"                            // 15
        "    std::cout << n;\n"                                                   // 16
        "    _ = take(move v);\n"                                                 // 17
        "    m := (move n);\n"                                                    // 18
        "}\n", true, {"condition-bindings"});
    const auto* moved = diagnostic_at(result, "use-after-move", 6);
    REQUIRE(moved != nullptr);
    CHECK(moved->message == "v was moved on line 5 and is used here");
    CHECK(moved->span.begin.column == 18);
    CHECK(has_diagnostic(result, "use-after-maybe-move", 11));
    CHECK(has_diagnostic(result, "use-after-move", 18));
    CHECK(count_of(result, "use-after") == 3);
}

TEST_CASE("a move out of a condition binding is followed",
          "[use-after-move][condition-bindings]") {
    const auto result = translate(
        "V: type == std::variant<int, std::string, std::pair<std::string, int>>;\n"  // 1
        "take: (move s: std::string) = { std::cout << s; }\n"                    // 2
        "f: (copy v: V, b: bool) = {\n"                                          // 3
        "    if v is std::string as s {\n"                                       // 4
        "        if b { take(move s); }\n"                                       // 5
        "        std::cout << s;\n"                                              // 6
        "    }\n"
        "    if v is std::pair<std::string, int>(a, n) {\n"                      // 8
        "        take(move a);\n"                                                // 9
        "        std::cout << a << n;\n"                                         // 10
        "    }\n"
        "}\n"
        "g: <T> (copy v: T) = {\n"                                               // 13
        "    if v is std::string as s {\n"                                       // 14
        "        take(move s);\n"                                                // 15
        "        std::cout << s;\n"                                              // 16
        "    }\n"
        "}\n"
        "main: () = { g(V(\"a\")); }\n", true, {"condition-bindings"});
    CHECK(has_diagnostic(result, "use-after-maybe-move", 6));
    CHECK(has_diagnostic(result, "use-after-move", 10));
    CHECK(has_diagnostic(result, "use-after-move", 16));
    CHECK(count_of(result, "use-after") == 3);
}

TEST_CASE("a standard class made by a constructor call is followed",
          "[use-after-move][hunt]") {
    const auto result = translate(
        "take: (move s: std::string) = { std::cout << s; }\n"
        "takev: (move v: std::vector<int>) = { }\n"
        "main: () = {\n"
        "    s := std::string(\"a\");\n"
        "    take(move s);\n"
        "    std::cout << s.size();\n"
        "    v := std::vector<int>(3);\n"
        "    takev(move v);\n"
        "    std::cout << v.size();\n"
        "}\n");
    CHECK(has_diagnostic(result, "use-after-move", 6));
    CHECK(has_diagnostic(result, "use-after-move", 9));
}

TEST_CASE("a use read before a move in the same statement is sequenced",
          "[use-after-move][patterns][hunt]") {
    const auto result = translate(
        "#include <string>\n"                                                    // 1
        "eat: (move s: std::string) -> bool = s.empty();\n"                      // 2
        "f: (n: int) = {\n"                                                      // 3
        "    a: std::string = \"a\";\n"                                          // 4
        "    _ = a.empty() && eat(move a);\n"                                    // 5
        "    b: std::string = \"b\";\n"                                          // 6
        "    _ = b.size() == 2 || !b.empty() || eat(move b);\n"                  // 7
        "    c: std::string = \"c\";\n"                                          // 8
        "    _ = inspect n -> bool { is 1 if c.empty() = true; is _ = eat(move c); };\n"  // 9
        "    d: std::string = \"d\";\n"                                          // 10
        "    _ = inspect d.size() -> bool { is 1 = false; is _ = eat(move d); };\n"  // 11
        "    e: std::string = \"e\";\n"                                          // 12
        "    _ = inspect n -> bool { is 1 if eat(move e) = true; is _ = e.empty(); };\n"  // 13
        "    g: std::string = \"g\";\n"                                          // 14
        "    _ = eat(move g) && g.empty();\n"                                    // 15
        "    h: std::string = \"h\";\n"                                          // 16
        "    _ = h.empty() + eat(move h);\n"                                     // 17
        "    k: std::string = \"k\";\n"                                          // 18
        "    _ = inspect k -> bool { is std::string as s = eat(move k) && s.empty(); is _ = false; };\n"  // 19
        "    m: std::string = \"m\";\n"                                          // 20
        "    _ = eat(move m) && eat(move m);\n"                                  // 21
        "}\n", true, {"patterns"});
    for (const auto line : {13u, 15u, 17u, 19u, 21u}) {
        const auto* same = diagnostic_at(result, "use-after-move", line);
        REQUIRE(same != nullptr);
        CHECK(same->message.ends_with(" is moved and used again in the same statement"));
    }
    CHECK(count_of(result, "use-after") == 5);
}

TEST_CASE("an out argument in a pattern after '|' does not initialize the alternative's value",
          "[patterns][hunt]") {
    const auto result = translate(
        "init: (out a: int) -> int = { a = 5; return 5; }\n"
        "f: (x: int) -> int = {\n"
        "    a: int;\n"
        "    return inspect x -> int { is (0) | (init(out a)) = a; is _ = 0; };\n"
        "}\n", false, {"patterns"});
    CHECK(has_diagnostic(result, "use-before-initialization", 4));
}

TEST_CASE("an inspect subject is read again after a move in a pattern or guard",
          "[use-after-move][patterns][hunt]") {
    const auto result = translate(
        "#include <string>\n"                                                    // 1
        "eat: (move s: std::string) -> bool = s.empty();\n"                      // 2
        "f: () = {\n"                                                            // 3
        "    a: std::string = \"a\";\n"                                          // 4
        "    _ = inspect a -> int { is std::string if eat(move a) = 1; is \"a\" = 2; is _ = 3; };\n"  // 5
        "    b: std::string = \"b\";\n"                                          // 6
        "    _ = inspect b -> int { is (eat(move b)) = 1; is _ = 2; };\n"        // 7
        "    c: std::string = \"c\";\n"                                          // 8
        "    _ = inspect c -> int { is \"c\" = eat(move c) as int; is _ = 2; };\n"  // 9
        "}\n", true, {"patterns"});
    CHECK(has_diagnostic(result, "use-after-move", 5));
    CHECK(has_diagnostic(result, "use-after-move", 7));
    CHECK(count_of(result, "use-after") == 2);
}

TEST_CASE("a move in a later operand of && or || is made on some paths",
          "[use-after-move][hunt]") {
    const auto result = translate(
        "#include <string>\n"                                                    // 1
        "eat: (move s: std::string) -> bool = s.empty();\n"                      // 2
        "f: (b: bool) -> bool = {\n"                                             // 3
        "    s: std::string = \"s\";\n"                                          // 4
        "    r := b && eat(move s);\n"                                           // 5
        "    _ = s.size();\n"                                                    // 6
        "    t: std::string = \"t\";\n"                                          // 7
        "    _ = eat(move t) || b;\n"                                            // 8
        "    return t.empty() || r;\n"                                           // 9
        "}\n", true);
    const auto* maybe = diagnostic_at(result, "use-after-maybe-move", 6);
    REQUIRE(maybe != nullptr);
    CHECK(maybe->message == "s may have been moved on line 5 and is used here");
    CHECK(has_diagnostic(result, "use-after-move", 9));
}

TEST_CASE("the bindings of a constructed std::tuple or std::pair are followed",
          "[use-after-move][hunt]") {
    const auto result = translate(take +
        "#include <tuple>\n"                                                  // 3
        "main: () = {\n"                                                      // 4
        "    (a, b) := std::tuple<std::string, int>(\"x\", 1);\n"             // 5
        "    take(move a); _ = a;\n"                                          // 6
        "    (c, d) := std::pair(std::string(\"x\"), 2);\n"                   // 7
        "    take(move c); _ = c;\n"                                          // 8
        "    (e, f) := std::tuple(\"x\", 2);\n"                               // 9
        "    take(move e); _ = e;\n"                                          // 10
        "    t := std::tuple<std::string, int>(\"x\", 1);\n"                  // 11
        "    take(move t); _ = t;\n"                                          // 12
        "}\n", true);
    CHECK(has_diagnostic(result, "use-after-move", 6));
    CHECK(has_diagnostic(result, "use-after-move", 8));
    CHECK(has_diagnostic(result, "use-after-move", 12));
    // `e` is a `const char*`, a scalar.
    CHECK(count_of(result, "use-after") == 3);
}

namespace {

auto translated(const std::string& source) -> cppfrontier::translation_result {
    auto options = cppfrontier::translation_options{};
    auto result = cppfrontier::translator{}.translate_source(source, options);
    REQUIRE_FALSE(result.has_errors());
    return result;
}

// The typed checks of `result` read with the facts `known`.
auto check_with(const cppfrontier::translation_result& result, const cppfrontier::test::fake_facts& known)
    -> std::vector<cppfrontier::diagnostic> {
    const auto scopes = cppfrontier::scope_model{result.program};
    auto found = std::vector<cppfrontier::diagnostic>{};
    cppfrontier::run_checks(cppfrontier::check_phase::typed,
                            {result.program, scopes, result.tokens, result.options, &known}, found);
    return found;
}

// The node of kind `kind` that lowering tagged at `line`:`column`.
auto node_at(const cppfrontier::translation_result& result, std::uint32_t line, std::uint32_t column,
             cppfrontier::node_kind kind) -> cppfrontier::cpp2_ref {
    for (const auto& range : result.lowered.main.map) {
        const auto& value = range.node;
        if (value.kind == kind && value.span.begin.line == line && value.span.begin.column == column) return value;
    }
    FAIL("no node at " << line << ":" << column);
    return {};
}

// The name node of `length` characters at `line`:`column`.
auto name_node(std::uint32_t line, std::uint32_t column, std::uint32_t length = 1) -> cppfrontier::cpp2_ref {
    return {0, {{line, column}, {line, column + length}}, cppfrontier::node_kind::name};
}

}

TEST_CASE("a name is followed when the facts give it a type that is not a scalar",
          "[use-after-move]") {
    auto known = cppfrontier::test::fake_facts{};
    const auto string = known.add_type({.cpp2 = "std::string", .cpp1 = "std::string"});
    const auto scalar = known.add_type({.cpp2 = "handle", .cpp1 = "handle", .scalar = true});
    known.types_of[{name_node(4, 5), cppfrontier::pattern_context}] = string;
    known.types_of[{name_node(6, 5), cppfrontier::pattern_context}] = scalar;
    const auto found = check_with(translated(take +
        "f: () = {\n"                          // 3
        "    a: std::string = \"a\";\n"        // 4
        "    take(move a); _ = a;\n"           // 5
        "    b: std::string = \"b\";\n"        // 6
        "    take(move b); _ = b;\n"           // 7
        // `c` has no type in the facts, as in a template's pattern.
        "    c: std::string = \"c\";\n"        // 8
        "    take(move c); _ = c;\n"           // 9
        "}\n"), known);
    REQUIRE(found.size() == 1);
    CHECK(found.front().code == "use-after-move");
    CHECK(found.front().span.begin.line == 5);
}

TEST_CASE("a local declared without a value has the type written for it, not its Cpp1 wrapper's",
          "[use-after-move]") {
    auto known = cppfrontier::test::fake_facts{};
    const auto wrapper = known.add_type({.cpp2 = "cpp2::impl::deferred_init<int>",
                                         .cpp1 = "cpp2::impl::deferred_init<int>"});
    const auto integer = known.add_type({.cpp2 = "int", .cpp1 = "int", .scalar = true});
    known.types_of[{name_node(4, 5), cppfrontier::pattern_context}] = wrapper;
    known.types_of[{{0, {{4, 8}, {4, 11}}, cppfrontier::node_kind::type}, cppfrontier::pattern_context}] = integer;
    const auto found = check_with(translated(take +
        "f: () = {\n"                          // 3
        "    n: int;\n"                        // 4
        "    n = 1;\n"                         // 5
        "    _ = n + std::abs(move n);\n"      // 6
        "}\n"), known);
    CHECK(found.empty());
}

TEST_CASE("a template is checked in each instantiation, with the types of that instantiation",
          "[use-after-move]") {
    auto known = cppfrontier::test::fake_facts{};
    const auto string = known.add_type({.cpp2 = "std::string", .cpp1 = "std::string"});
    const auto integer = known.add_type({.cpp2 = "int", .cpp1 = "int", .scalar = true});
    const auto dependent = known.add_type({.cpp2 = "T", .cpp1 = "T", .dependent = true});
    const auto result = translated(
        "sink: <T> (move x: T) = { }\n"                      // 1
        "f: <T> (copy x: T) = { sink(move x); _ = x; }\n");  // 2
    const auto entity = node_at(result, 2, 1, cppfrontier::node_kind::declaration);
    const auto with_string = known.add_instantiation(entity, "f<std::string>");
    const auto with_int = known.add_instantiation(entity, "f<int>");
    known.types_of[{name_node(2, 14), cppfrontier::pattern_context}] = dependent;
    known.types_of[{name_node(2, 14), with_string}] = string;
    known.types_of[{name_node(2, 14), with_int}] = integer;
    const auto found = check_with(result, known);
    REQUIRE(found.size() == 1);
    CHECK(found.front().message == "x was moved on line 2 and is used here (in `f<std::string>`)");
}

TEST_CASE("a call that gives a moved name a new value ends the moved state", "[use-after-move]") {
    const auto result = translate(take +
        "f: (inout in: std::istream) = {\n"
        "    s: std::string = \"a\";\n"
        "    take(move s);\n"
        "    s.clear();\n"
        "    take(move s);\n"
        "    _ = std::getline(in, s);\n"
        "    take(move s);\n"
        "    in >> s;\n"
        "    take(move s);\n"
        "    _ = s.size();\n"                       // line 12
        "    s.clear();\n"
        "    while std::getline(in, s) && !s.empty() { take(move s); }\n"
        "}\n");
    for (const auto& issue : result.diagnostics) INFO(issue.message);
    CHECK(count_of(result, "") == 1);
    CHECK(has_diagnostic(result, "use-after-move", 12));
}

TEST_CASE("a move and a refill in one statement are taken in their order", "[use-after-move]") {
    const auto result = translate(
        "taken: (move s: std::string) -> bool = { return s.empty(); }\n"
        "f: (inout in: std::istream) = {\n"
        "    s: std::string = \"a\";\n"
        "    if std::getline(in, s) && taken(move s) { }\n"
        "    _ = s.size();\n"                       // line 5
        "    t: std::string = \"a\";\n"
        "    if taken(move t) && std::getline(in, t) && t.empty() { }\n"
        "    u: std::string = \"a\";\n"
        "    if std::getline(in, u) && taken(move u) && u.empty() { }\n"   // line 9
        "}\n");
    CHECK(count_of(result, "") == 2);
    CHECK(has_diagnostic(result, "use-after-maybe-move", 5));
    CHECK(has_diagnostic(result, "use-after-move", 9));
}

TEST_CASE("a comparison with nullptr is no use of a moved name", "[use-after-move]") {
    const auto result = translate("#include <memory>\n"
        "drop: (move p: std::unique_ptr<int>) = { _ = p.get(); }\n"
        "f: () -> bool = {\n"
        "    p := std::make_unique<int>(1);\n"
        "    drop(move p);\n"
        "    if p != nullptr { return false; }\n"
        "    q := std::make_unique<int>(1);\n"
        "    drop(move q);\n"
        "    _ = q.get();\n"
        "    return (p) == nullptr && nullptr == p;\n"
        "}\n");
    CHECK(count_of(result, "") == 1);
    CHECK(has_diagnostic(result, "use-after-move", 9));
}
