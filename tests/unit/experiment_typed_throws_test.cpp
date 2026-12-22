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
}

TEST_CASE("typed throws leaves an out parameter of an error uninitialized to the checks",
          "[experiments][typed-throws]") {
    CHECK(codes(translate("f: (out x: int) throws(int) = { throw(1); x = 1; }\n")) ==
          list{"use-before-initialization"});
}

TEST_CASE("throws(E) names its experiment", "[experiments][typed-throws]") {
    CHECK(codes(translate("f: () throws(int) -> int = 1;\n", false)) == list{"experiment-form"});
}
