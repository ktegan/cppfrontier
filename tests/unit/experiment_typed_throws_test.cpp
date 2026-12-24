#include <catch2/catch_all.hpp>
#include <cppfrontier/translator.hpp>
#include "../support/typed_translation.hpp"

#include <string>
#include <vector>

namespace {

// The translation of `source`, with the typed checks when it has no errors.
auto translate(const std::string& source, bool enabled = true) -> cppfrontier::translation_result {
    auto options = cppfrontier::translation_options{};
    if (enabled) REQUIRE(options.experiments.enable("typed-throws"));
    return cppfrontier::test::translate_typed(
        "#include <exception>\n#include <expected>\n#include <string>\n" + source, options);
}

auto codes(const cppfrontier::translation_result& result) -> std::vector<std::string> {
    auto found = std::vector<std::string>{};
    for (const auto& issue : result.diagnostics) found.push_back(issue.code);
    return found;
}

using list = std::vector<std::string>;

constexpr auto parse =
    "parse: (s: std::string) throws(std::string) -> int = {\n"
    "    if s.empty() { throw(\"empty\"); }\n"
    "    return 1;\n"
    "}\n";

}

TEST_CASE("typed throws returns a std::expected", "[experiments][typed-throws]") {
    const auto result = translate(std::string{parse} +
        "twice: (s: std::string) throws(std::string) -> int = parse(s)? * 2;\n"
        "check: (s: std::string) throws(std::string) = {\n"
        "    if s == \"skip\" { return; }\n"
        "    _ = parse(s)?;\n"
        "}\n"
        "never: () throws(std::string) = throw(\"never\");\n");
    INFO(result.cpp1);
    REQUIRE_FALSE(result.has_errors());
    const auto has = [&](std::string_view text) { return result.cpp1.find(text) != std::string::npos; };
    CHECK(has("#include \"cpp2try.h\""));
    CHECK(has("[[nodiscard]] auto parse(cpp2::impl::in<std::string> s) -> std::expected<int, std::string>"));
    CHECK(has("return cpp2::try_error(\"empty\");"));
    CHECK(has("return cpp2::try_error(\"never\");"));
    CHECK(has("[[nodiscard]] auto check(cpp2::impl::in<std::string> s) -> std::expected<void, std::string>"));
    CHECK(has("return std::expected<void, std::string>{};"));
}

TEST_CASE("typed throws leaves other functions and rethrows alone", "[experiments][typed-throws]") {
    const auto result = translate(
        "plain: () throws -> int = { throw(1); }\n"
        "f: () throws(int) -> int = {\n"
        "    g := :() -> int = { throw(2); };\n"
        "    try { return g(); }\n"
        "    catch (e: int) { throw(e); }\n"
        "    catch (_) { throw; }\n"
        "}\n");
    INFO(result.cpp1);
    REQUIRE_FALSE(result.has_errors());
    CHECK(result.cpp1.find("throw(1)") != std::string::npos);
    CHECK(result.cpp1.find("throw(2)") != std::string::npos);
    CHECK(result.cpp1.find("return cpp2::try_error(e);") != std::string::npos);
    CHECK(result.cpp1.find("throw;") != std::string::npos);
}

TEST_CASE("typed throws reports errors that are ignored or not passed on", "[experiments][typed-throws]") {
    const auto text = std::string{parse};
    CHECK(codes(translate(text + "f: () = { parse(\"\"); }\n")) == list{"typed-throws-ignored"});
    CHECK(codes(translate(text + "f: () = { _ = parse(\"\"); }\n")).empty());
    CHECK(codes(translate(text + "f: () throws(std::string) -> int = parse(\"\");\n")) == list{"typed-throws-return"});
    CHECK(codes(translate(text + "f: () throws(int) -> std::expected<int, std::string> = parse(\"\");\n")).empty());
    CHECK(codes(translate("f: () throws(int) -> int = { try { throw(1); } catch (_) { return 1; } }\n")) ==
          list{"typed-throws-try"});
    // The handler of an inner `try` is in the outer one, whose handlers follow.
    CHECK(codes(translate("f: () throws(int) -> int = {\n"
                          "    try { try { return 1; } catch (_) { throw(1); } }\n"
                          "    catch (_) { throw(2); }\n"
                          "}\n")) == list{"typed-throws-try"});
    // A function expression in a `try` has its own errors.
    CHECK(codes(translate("f: () throws(int) -> int = {\n"
                          "    try { g := :() throws(int) -> int = { throw(1); }; return g()?; }\n"
                          "    catch (_) { throw(2); }\n"
                          "}\n")).empty());
}

TEST_CASE("typed throws returns the error of a throw nested in other statements", "[experiments][typed-throws]") {
    // In a condition's branch inside a `try`, the handlers still would not catch it.
    CHECK(codes(translate("f: (b: bool) throws(int) -> int = {\n"
                          "    try { if b { throw(1); } else { return 1; } }\n"
                          "    catch (_) { if b { throw(2); } }\n"
                          "    return 3;\n"
                          "}\n")) == list{"typed-throws-try"});
    const auto result = translate(
        "f: (x: int) throws(std::string) -> int = {\n"
        "    for (1, 2) do (i) { if i == x { throw(\"in \" + std::to_string(i)); } }\n"
        "    throw /* why */ ((:(n: int) -> std::string = std::to_string(n))(x));\n"
        "}\n");
    INFO(result.cpp1);
    REQUIRE_FALSE(result.has_errors());
    CHECK(result.cpp1.find("return cpp2::try_error(\"in \" + std::to_string(") != std::string::npos);
    CHECK(result.cpp1.find("return cpp2::try_error(") != result.cpp1.rfind("return cpp2::try_error("));
    CHECK(result.cpp1.find(";;") == std::string::npos);
    CHECK(result.cpp1.find("throw") == std::string::npos);
    // As elsewhere, nothing follows the value thrown.
    CHECK(codes(translate("f: () throws(int) -> int = { throw(1) + 2; }\n")) == list{"throw-operand"});
    CHECK(codes(translate("f: () throws(int) -> int = throw(1) + 2;\n")) == list{"throw-operand"});
}

TEST_CASE("typed throws leaves an out parameter of an error uninitialized to the checks",
          "[experiments][typed-throws]") {
    CHECK(codes(translate("f: (out x: int) throws(int) = { throw(1); x = 1; }\n")) ==
          list{"use-before-initialization"});
}

TEST_CASE("typed throws: an error leaves the named return values uninitialized and postconditions unchecked",
          "[experiments][typed-throws]") {
    const auto result = translate(std::string{parse} +
        "f: (s: std::string) throws(std::string) -> (a: int, b: int) post(a > 0) = {\n"
        "    if s == \"x\" { throw(\"x\"); }\n"
        "    a = parse(s)?;\n"
        "    b = 2;\n"
        "}\n");
    INFO(result.cpp1);
    REQUIRE_FALSE(result.has_errors());
    const auto has = [&](std::string_view text) { return result.cpp1.find(text) != std::string::npos; };
    CHECK(has("-> std::expected<f_ret, std::string>"));
    CHECK(has("cpp2_finally_presuccess.dismiss(); return cpp2::try_error(\"x\");"));
    CHECK(has("{ cpp2_finally_presuccess.dismiss(); return cpp2::try_failure("));
    CHECK(codes(translate("f: (b: bool) throws(int) -> (a: int) = { if b { throw(1); } }\n")) ==
          list{"use-before-initialization"});
}

TEST_CASE("typed throws: a function type declares its error", "[experiments][typed-throws]") {
    const auto result = translate(std::string{parse} +
        "f: (g: *(s: std::string) throws(std::string) -> int) throws(std::string) -> int = g(\"a\")?;\n"
        "h: () throws(std::string) -> int = f(parse&)?;\n");
    INFO(result.cpp1);
    CHECK_FALSE(result.has_errors());
    CHECK(codes(translate("f: (g: *(s: int) throws(int) -> int) = { _ = g; }\n", false)) == list{"experiment-form"});
}

TEST_CASE("throws(E) names its experiment", "[experiments][typed-throws]") {
    CHECK(codes(translate("f: () throws(int) -> int = 1;\n", false)) == list{"experiment-form"});
}
