#include <catch2/catch_all.hpp>
#include <cppfrontier/translator.hpp>

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <string>

#include "test_support.hpp"

namespace {

auto count_occurrences(const std::string& text, std::string_view needle) -> std::size_t {
    auto count = std::size_t{0};
    for (auto position = text.find(needle); position != std::string::npos;
         position = text.find(needle, position + needle.size())) {
        ++count;
    }
    return count;
}

auto compile_check(const std::string& cpp1) -> bool {
#if defined(__unix__) || defined(__APPLE__)
    const auto scratch = test_support::scratch_dir("cppfrontier-value-reflection");
    const auto source_path = scratch / "value-reflection.cpp";
    test_support::write_file(source_path, cpp1);
    const auto result = test_support::run_process(
        {CPPFRONTIER_GXX, "-std=c++23", "-I", CPPFRONTIER_RUNTIME_INCLUDE, "-fsyntax-only",
         source_path.string()}, scratch, std::chrono::seconds{60});
    return !result.timed_out && result.exit_status == 0;
#else
    (void)cpp1;
    return true;
#endif
}

}

TEST_CASE("@value inserts a valid assignment member and symbol", "[reflection]") {
    auto result = cppfrontier::translator{}.translate_source("Point: @value type = { x: int = 0; }\n");
    CHECK_FALSE(result.has_errors());
    CHECK(result.cpp1.find("private: int x {0};") != std::string::npos);
    CHECK(result.cpp1.find("auto operator=([[maybe_unused]] Point const& that) -> Point&") != std::string::npos);
    CHECK(result.cpp1.find("};") != std::string::npos);
    CHECK(compile_check(result.cpp1));
}

TEST_CASE("@value copy assignment copies member values", "[reflection][runtime]") {
    const auto source = std::string{
        "Point: @value type = { x: int = 3; get: (this) -> int = x; }\n"
        "main: () -> int = {\n"
        "    first := Point();\n"
        "    other := Point();\n"
        "    other = first;\n"
        "    if other.get() != 3 { return 3; }\n"
        "    second := Point();\n"
        "    if second.get() != 3 { return 1; }\n"
        "    return second.get() - 3;\n"
        "}\n"};
    const auto translation = cppfrontier::translator{}.translate_source(source);
    INFO(translation.cpp1);
    REQUIRE_FALSE(translation.has_errors());

    const auto scratch = test_support::scratch_dir("cppfrontier-value-runtime");
    const auto cpp1_path = scratch / "value-runtime.cpp";
    const auto executable_path = scratch / "value-runtime";
    test_support::write_file(cpp1_path, translation.cpp1);
    const auto compiler_result = test_support::run_process({CPPFRONTIER_GXX, "-std=c++23", "-I",
        CPPFRONTIER_RUNTIME_INCLUDE, "-o", executable_path.string(), cpp1_path.string()}, scratch,
        std::chrono::seconds{60});
    INFO(compiler_result.output);
    REQUIRE_FALSE(compiler_result.timed_out);
    REQUIRE(compiler_result.exit_status == 0);
    const auto run_result = test_support::run_process(
        {executable_path.string()}, scratch, std::chrono::seconds{10});
    INFO(run_result.output);
    REQUIRE_FALSE(run_result.timed_out);
    CHECK(run_result.exit_status == 0);
}

TEST_CASE("nested @value types receive generated assignment", "[reflection][types]") {
    const auto result = cppfrontier::translator{}.translate_source(
        "Outer: type = { Inner: @value type = { x: int = 0; } }\n");
    INFO(result.cpp1);
    REQUIRE_FALSE(result.has_errors());
    CHECK(result.cpp1.find("auto operator=([[maybe_unused]] Inner const& that) -> Inner&") != std::string::npos);
}

TEST_CASE("@copy_constructible generates memberwise copy and move constructors",
          "[reflection][copy-constructible]") {
    const auto result = cppfrontier::translator{}.translate_source(
        "Widget: @copy_constructible type = {\n"
        "    value: int = 7;\n"
        "    operator=: (out this) = { }\n"
        "}\n");
    INFO(result.cpp1);
    REQUIRE_FALSE(result.has_errors());
    CHECK(result.cpp1.find("Widget([[maybe_unused]] Widget const& that) : value{that.value} { }") !=
          std::string::npos);
    CHECK(result.cpp1.find("Widget([[maybe_unused]] Widget&& that) noexcept : value{cpp2::move(that).value} { }") !=
          std::string::npos);
    CHECK(compile_check(result.cpp1));
}

TEST_CASE("user-written default construction retains its body",
          "[reflection][copy-constructible]") {
    const auto result = cppfrontier::translator{}.translate_source(
        "Widget: @copy_constructible type = {\n"
        "    value: int = 0;\n"
        "    operator=: (out this) = { value = 9; }\n"
        "}\n");
    INFO(result.cpp1);
    REQUIRE_FALSE(result.has_errors());
    CHECK(result.cpp1.find("Widget();") != std::string::npos);
    CHECK(result.cpp1.find("explicit Widget()") == std::string::npos);
    CHECK(result.cpp1.find(": value{9}") != std::string::npos);
}

TEST_CASE("@copy_constructible initializes members in declaration order",
          "[reflection][copy-constructible][members]") {
    const auto result = cppfrontier::translator{}.translate_source(
        "Pair: @copy_constructible type = {\n"
        "    first: int = 1;\n"
        "    second: int = 2;\n"
        "    operator=: (out this) = { }\n"
        "}\n");
    INFO(result.cpp1);
    REQUIRE_FALSE(result.has_errors());
    CHECK(result.cpp1.find(
        "Pair([[maybe_unused]] Pair const& that) : first{that.first}, second{that.second} { }") !=
        std::string::npos);
    CHECK(result.cpp1.find(
        "Pair([[maybe_unused]] Pair&& that) noexcept : first{cpp2::move(that).first}, "
        "second{cpp2::move(that).second} { }") != std::string::npos);
    CHECK(compile_check(result.cpp1));
}

TEST_CASE("@copy_constructible preserves values through copy and move",
          "[reflection][copy-constructible][runtime]") {
    const auto source = std::string{
        "Widget: @copy_constructible type = {\n"
        "    value: int = 7;\n"
        "    operator=: (out this) = { }\n"
        "    get: (this) -> int = value;\n"
        "}\n"
        "main: () -> int = {\n"
        "    first: Widget = ();\n"
        "    second: Widget = first;\n"
        "    third: Widget = (move first);\n"
        "    if second.get() == 7 && third.get() == 7 { return 0; } return 1;\n"
        "}\n"};
    const auto translation = cppfrontier::translator{}.translate_source(source);
    INFO(translation.cpp1);
    REQUIRE_FALSE(translation.has_errors());

    const auto scratch = test_support::scratch_dir("cppfrontier-copy-constructible");
    const auto cpp1_path = scratch / "copy-constructible.cpp";
    const auto executable_path = scratch / "copy-constructible";
    test_support::write_file(cpp1_path, translation.cpp1);
    const auto compiler_result = test_support::run_process({CPPFRONTIER_GXX, "-std=c++23", "-I",
        CPPFRONTIER_RUNTIME_INCLUDE, "-o", executable_path.string(), cpp1_path.string()}, scratch,
        std::chrono::seconds{60});
    INFO(compiler_result.output);
    REQUIRE_FALSE(compiler_result.timed_out);
    REQUIRE(compiler_result.exit_status == 0);
    const auto run_result = test_support::run_process(
        {executable_path.string()}, scratch, std::chrono::seconds{10});
    INFO(run_result.output);
    REQUIRE_FALSE(run_result.timed_out);
    CHECK(run_result.exit_status == 0);
}

TEST_CASE("@copy_constructible respects user-written copy construction",
          "[reflection][copy-constructible]") {
    const auto result = cppfrontier::translator{}.translate_source(
        "Widget: @copy_constructible type = {\n"
        "    value: int = 7;\n"
        "    operator=: (out this) = { }\n"
        "    operator=: (out this, that) = { value = that.value + 1; }\n"
        "}\n");
    INFO(result.cpp1);
    REQUIRE_FALSE(result.has_errors());
    // Declared once in the type and defined once after it.
    const auto copy_signature = std::string{"\nWidget([[maybe_unused]] Widget const& that)"};
    CHECK(result.cpp1.find("Widget::Widget([[maybe_unused]] Widget const& that)") != std::string::npos);
    const auto first_copy = result.cpp1.find(copy_signature);
    REQUIRE(first_copy != std::string::npos);
    CHECK(result.cpp1.find(copy_signature, first_copy + copy_signature.size()) ==
          std::string::npos);
    CHECK(result.cpp1.find("value{that.value}") == std::string::npos);
    CHECK(result.cpp1.find("Widget([[maybe_unused]] Widget&& that) noexcept") != std::string::npos);
}

TEST_CASE("@copy_constructible diagnoses move-only user construction",
          "[reflection][copy-constructible][diagnostics]") {
    const auto result = cppfrontier::translator{}.translate_source(
        "Widget: @copy_constructible type = {\n"
        "    value: int = 7;\n"
        "    operator=: (out this) = { }\n"
        "    operator=: (out this, move that) = { value = that.value; }\n"
        "}\n");
    CHECK(result.has_errors());
    CHECK(std::any_of(result.diagnostics.begin(), result.diagnostics.end(),
        [](const auto& diagnostic) {
            return diagnostic.code == "copy-constructible-partial";
        }));
}

TEST_CASE("@copy_constructible requires a type declaration",
          "[reflection][copy-constructible][diagnostics]") {
    const auto result = cppfrontier::translator{}.translate_source(
        "value: @copy_constructible int = 0;\n");
    CHECK(result.has_errors());
    CHECK(std::any_of(result.diagnostics.begin(), result.diagnostics.end(),
        [](const auto& diagnostic) {
            return diagnostic.code == "metafunction-requires-type";
        }));
}

TEST_CASE("@singleton generates a private constructor and lazy accessor",
          "[reflection][singleton]") {
    const auto source = std::string{
        "Counter: @singleton type = {\n"
        "    value: int = 0;\n"
        "    increment: (inout this) -> int = { value += 1; return value; }\n"
        "}\n"
        "main: () -> int = {\n"
        "    first := Counter::instance().increment();\n"
        "    second := Counter::instance().increment();\n"
        "    if first == 1 && second == 2 { return 0; } return 1;\n"
        "}\n"};
    const auto translation = cppfrontier::translator{}.translate_source(source);
    INFO(translation.cpp1);
    for (const auto& diagnostic : translation.diagnostics) {
        INFO(diagnostic.code << ": " << diagnostic.message);
    }
    REQUIRE_FALSE(translation.has_errors());
    CHECK(translation.cpp1.find("private: Counter();") != std::string::npos);
    CHECK(translation.cpp1.find("public: [[nodiscard]] static auto instance() -> Counter&") !=
          std::string::npos);
    CHECK(translation.cpp1.find("static Counter _instance {};") != std::string::npos);
    CHECK(translation.cpp1.find("Counter::Counter() {}") != std::string::npos);
    CHECK(translation.cpp1.find("Counter(Counter const&) = delete;") != std::string::npos);
    CHECK(translation.cpp1.find(
        "auto operator=(Counter const&) -> void = delete;") != std::string::npos);

    const auto scratch = test_support::scratch_dir("cppfrontier-singleton");
    const auto cpp1_path = scratch / "singleton.cpp";
    const auto executable_path = scratch / "singleton";
    test_support::write_file(cpp1_path, translation.cpp1);
    const auto compiler_result = test_support::run_process({CPPFRONTIER_GXX, "-std=c++23", "-I",
        CPPFRONTIER_RUNTIME_INCLUDE, "-o", executable_path.string(), cpp1_path.string()}, scratch,
        std::chrono::seconds{60});
    INFO(compiler_result.output);
    REQUIRE_FALSE(compiler_result.timed_out);
    REQUIRE(compiler_result.exit_status == 0);
    const auto run_result = test_support::run_process(
        {executable_path.string()}, scratch, std::chrono::seconds{10});
    INFO(run_result.output);
    REQUIRE_FALSE(run_result.timed_out);
    CHECK(run_result.exit_status == 0);
}

TEST_CASE("@singleton rejects copying", "[reflection][singleton][compile-failure]") {
    const auto source = std::string{
        "Counter: @singleton type = { value: int = 0; }\n"
        "main: () -> int = {\n"
        "    copy := Counter::instance();\n"
        "    return copy.value;\n"
        "}\n"};
    const auto translation = cppfrontier::translator{}.translate_source(source);
    INFO(translation.cpp1);
    REQUIRE_FALSE(translation.has_errors());

    const auto scratch = test_support::scratch_dir("cppfrontier-singleton-copy");
    const auto cpp1_path = scratch / "singleton-copy.cpp";
    test_support::write_file(cpp1_path, translation.cpp1);
    const auto compiler_result = test_support::run_process({CPPFRONTIER_GXX, "-std=c++23", "-I",
        CPPFRONTIER_RUNTIME_INCLUDE, "-fsyntax-only", cpp1_path.string()}, scratch,
        std::chrono::seconds{60});
    INFO(compiler_result.output);
    REQUIRE_FALSE(compiler_result.timed_out);
    CHECK(compiler_result.exit_status != 0);
}

TEST_CASE("@singleton rejects user constructors and uninitialized data members",
          "[reflection][singleton][diagnostics]") {
    const auto constructor = cppfrontier::translator{}.translate_source(
        "Bad: @singleton type = {\n"
        "    operator=: (out this) = { }\n"
        "}\n");
    CHECK(constructor.has_errors());
    CHECK(std::any_of(constructor.diagnostics.begin(), constructor.diagnostics.end(),
        [](const auto& diagnostic) { return diagnostic.code == "singleton-constructor"; }));

    const auto member = cppfrontier::translator{}.translate_source(
        "Bad: @singleton type = { value: int; }\n");
    CHECK(member.has_errors());
    CHECK(std::any_of(member.diagnostics.begin(), member.diagnostics.end(),
        [](const auto& diagnostic) {
            return diagnostic.code == "singleton-member-initializer";
        }));
}

TEST_CASE("ordinary types receive default construction and deleted copies",
          "[reflection][special-members]") {
    const auto result = cppfrontier::translator{}.translate_source(
        "Widget: type = { value: int = 1; }\n");
    INFO(result.cpp1);
    REQUIRE_FALSE(result.has_errors());
    CHECK(result.cpp1.find("Widget() = default;") != std::string::npos);
    CHECK(result.cpp1.find("Widget(Widget const&) = delete;") != std::string::npos);
    CHECK(result.cpp1.find("auto operator=(Widget const&) -> void = delete;") !=
          std::string::npos);
    CHECK(compile_check(result.cpp1));
}

TEST_CASE("value-set constructor and assignment metadata is distinct",
          "[reflection][special-members][ir]") {
    const auto translation = cppfrontier::translator{}.translate_source(
        "Widget: type = {\n"
        "    value: int = 1;\n"
        "    operator=: (out this, source: int) = { value = source; }\n"
        "    operator=: (inout this, source: int) = { value = source; }\n"
        "}\n");
    REQUIRE_FALSE(translation.has_errors());
    REQUIRE(translation.program.declarations.size() == 1);
    REQUIRE(translation.program.declarations[0].members.size() == 5);
    const auto& constructor = translation.program.declarations[0].members[1];
    const auto& assignment = translation.program.declarations[0].members[2];
    CHECK(constructor.special_member ==
          cppfrontier::ir_declaration::special_member_kind::converting_constructor);
    CHECK(assignment.special_member ==
          cppfrontier::ir_declaration::special_member_kind::converting_assignment);
}

TEST_CASE("conversion construction suppresses only the default constructor",
          "[reflection][special-members]") {
    const auto result = cppfrontier::translator{}.translate_source(
        "Widget: type = {\n"
        "    value: int = 1;\n"
        "    operator=: (out this, source: int) = { value = source; }\n"
        "}\n");
    INFO(result.cpp1);
    REQUIRE_FALSE(result.has_errors());
    CHECK(result.cpp1.find("Widget() = default;") == std::string::npos);
    CHECK(result.cpp1.find("Widget(cpp2::impl::in<") != std::string::npos);
    CHECK(result.cpp1.find("Widget(Widget const&) = delete;") != std::string::npos);
    CHECK(compile_check(result.cpp1));
}

TEST_CASE("a general that constructor permits Cpp1 copy construction",
          "[reflection][special-members]") {
    const auto result = cppfrontier::translator{}.translate_source(
        "Widget: type = {\n"
        "    value: int = 1;\n"
        "    operator=: (out this, that) = { value = that.value; }\n"
        "}\n");
    INFO(result.cpp1);
    REQUIRE_FALSE(result.has_errors());
    CHECK(result.cpp1.find("Widget([[maybe_unused]] Widget const& that)") != std::string::npos);
    CHECK(result.cpp1.find("Widget(Widget const&) = delete;") == std::string::npos);
    CHECK(result.cpp1.find("auto operator=(Widget const&) -> void = delete;") ==
          std::string::npos);
    CHECK(compile_check(result.cpp1));
}

TEST_CASE("inout that assignment lowers to copy assignment",
          "[reflection][special-members][assignment]") {
    const auto result = cppfrontier::translator{}.translate_source(
        "Widget: type = {\n"
        "    value: int = 1;\n"
        "    operator=: (inout this, that) = { value = that.value; }\n"
        "}\n");
    INFO(result.cpp1);
    REQUIRE_FALSE(result.has_errors());
    CHECK(result.cpp1.find("auto operator=([[maybe_unused]] Widget const& that) -> Widget&") !=
          std::string::npos);
    CHECK(result.cpp1.find("Widget(Widget const&) = delete;") != std::string::npos);
    CHECK(count_occurrences(result.cpp1, "return *this;") == 2);
    CHECK(compile_check(result.cpp1));
}

TEST_CASE("assignment operators return this from every body form",
          "[reflection][special-members][assignment][epilogue]") {
    const auto result = cppfrontier::translator{}.translate_source(
        "Widget: type = {\n"
        "    value: int = 1;\n"
        "    operator=: (inout this, that) = { value = that.value; }\n"
        "    operator=: (inout this, move that) = { value = that.value; }\n"
        "    operator=: (inout this, source: int) = value = source;\n"
        "}\n");
    INFO(result.cpp1);
    REQUIRE_FALSE(result.has_errors());
    CHECK(result.cpp1.find("auto operator=([[maybe_unused]] Widget const& that) -> Widget&") !=
          std::string::npos);
    CHECK(result.cpp1.find("auto operator=([[maybe_unused]] Widget&& that) noexcept -> Widget&") !=
          std::string::npos);
    CHECK(result.cpp1.find("auto operator=(cpp2::impl::in<int> source) -> Widget&") !=
          std::string::npos);
    CHECK(count_occurrences(result.cpp1, "return *this;") == 3);
    CHECK(compile_check(result.cpp1));
}

TEST_CASE("a general that constructor generates the complete value set",
          "[reflection][special-members][value-set]") {
    const auto result = cppfrontier::translator{}.translate_source(
        "Widget: type = {\n"
        "    value: int = 1;\n"
        "    operator=: (out this, that) = { value = that.value + 1; }\n"
        "}\n");
    INFO(result.cpp1);
    REQUIRE_FALSE(result.has_errors());
    CHECK(result.cpp1.find("Widget([[maybe_unused]] Widget&& that) noexcept") != std::string::npos);
    CHECK(result.cpp1.find("auto operator=([[maybe_unused]] Widget const& that) -> Widget&") !=
          std::string::npos);
    CHECK(result.cpp1.find("auto operator=([[maybe_unused]] Widget&& that) noexcept -> Widget&") !=
          std::string::npos);
    CHECK(result.cpp1.find("value = that.value + 1;") != std::string::npos);
    CHECK(result.cpp1.find("value = cpp2::move(that).value + 1;") != std::string::npos);
    CHECK(compile_check(result.cpp1));
}

TEST_CASE("a specific value-set member suppresses general generation",
          "[reflection][special-members][value-set]") {
    const auto result = cppfrontier::translator{}.translate_source(
        "Widget: type = {\n"
        "    value: int = 1;\n"
        "    operator=: (out this, that) = { value = that.value; }\n"
        "    operator=: (inout this, that) = { value = that.value + 2; }\n"
        "}\n");
    INFO(result.cpp1);
    REQUIRE_FALSE(result.has_errors());
    CHECK(result.cpp1.find("Widget([[maybe_unused]] Widget&& that) noexcept") != std::string::npos);
    CHECK(result.cpp1.find("auto operator=([[maybe_unused]] Widget&& that) noexcept -> Widget&") !=
          std::string::npos);
    CHECK(result.cpp1.find("value = that.value + 2;") != std::string::npos);
    CHECK(compile_check(result.cpp1));
}

TEST_CASE("copy assignment generates move assignment without general assignment",
          "[reflection][special-members][value-set]") {
    const auto result = cppfrontier::translator{}.translate_source(
        "Widget: type = {\n"
        "    value: int = 1;\n"
        "    operator=: (out this, that) = { value = that.value; }\n"
        "    operator=: (out this, move that) = { value = that.value; }\n"
        "    operator=: (inout this, that) = { value = that.value + 3; }\n"
        "}\n");
    INFO(result.cpp1);
    REQUIRE_FALSE(result.has_errors());
    CHECK(result.cpp1.find("auto operator=([[maybe_unused]] Widget&& that) noexcept -> Widget&") !=
          std::string::npos);
    CHECK(result.cpp1.find("value = cpp2::move(that).value + 3;") != std::string::npos);
    CHECK(compile_check(result.cpp1));
}

TEST_CASE("explicit move operations move-render their bodies",
          "[reflection][special-members][move-that]") {
    const auto result = cppfrontier::translator{}.translate_source(
        "Widget: type = {\n"
        "    value: int = 1;\n"
        "    operator=: (out this) = { }\n"
        "    operator=: (out this, move that) = { value = that.value; }\n"
        "    operator=: (inout this, move that) = { value = that.value + 1; }\n"
        "}\n");
    INFO(result.cpp1);
    REQUIRE_FALSE(result.has_errors());
    CHECK(result.cpp1.find(": value{cpp2::move(that).value}") != std::string::npos);
    CHECK(result.cpp1.find("value = cpp2::move(that).value + 1;") != std::string::npos);
    CHECK(compile_check(result.cpp1));
}

TEST_CASE("a move function moves only at the definite last use of that",
          "[reflection][special-members][move-that]") {
    const auto translate = [](std::string_view body) {
        return cppfrontier::translator{}.translate_source(
            "Widget: type = {\n"
            "    a: std::string = ();\n"
            "    b: std::string = ();\n"
            "    id: int = 0;\n"
            "    operator=: (out this) = { }\n"
            "    operator=: (out this, move that) = " + std::string{body} + "\n"
            "    f: (s: std::string) -> std::string = s;\n"
            "    get: (move this) -> std::string = a;\n"
            "}\n");
    };
    SECTION("members read once") {
        const auto result = translate("{ a = that.a; b = that.b; }");
        INFO(result.cpp1);
        REQUIRE_FALSE(result.has_errors());
        CHECK(result.cpp1.find(": a{that.a}, b{cpp2::move(that).b}, id{cpp2::move(that).id}") !=
              std::string::npos);
        CHECK(compile_check(result.cpp1));
    }
    SECTION("a member read twice") {
        const auto result = translate("{ a = that.a; b = f(that.a); }");
        INFO(result.cpp1);
        REQUIRE_FALSE(result.has_errors());
        CHECK(result.cpp1.find(": a{that.a}, b{f(cpp2::move(that).a)}") != std::string::npos);
        CHECK(compile_check(result.cpp1));
    }
    SECTION("an assignment to that is the last use and is not moved") {
        const auto result = translate("{ a = that.a; id = that.id; that.id = 0; }");
        INFO(result.cpp1);
        REQUIRE_FALSE(result.has_errors());
        CHECK(result.cpp1.find(": a{that.a}, b{cpp2::move(that).b}, id{that.id}") !=
              std::string::npos);
        CHECK(result.cpp1.find("    that.id = 0;") != std::string::npos);
        CHECK(result.cpp1.find("cpp2::move(that).id = 0") == std::string::npos);
        CHECK(compile_check(result.cpp1));
    }
    SECTION("an explicit move") {
        const auto result = translate("{ a = (move that.a); id = that.id; that.id = 0; }");
        INFO(result.cpp1);
        REQUIRE_FALSE(result.has_errors());
        CHECK(result.cpp1.find(": a{std::move(that.a)}, b{cpp2::move(that).b}, id{that.id}") !=
              std::string::npos);
        CHECK(compile_check(result.cpp1));
    }
    SECTION("a UFCS call as the last use") {
        const auto result = translate("{ a = that.a; x := that.get(); }");
        INFO(result.cpp1);
        REQUIRE_FALSE(result.has_errors());
        // A use of `that` as a whole keeps the generated defaults copies.
        CHECK(result.cpp1.find(": a{that.a}, b{that.b}, id{that.id}") != std::string::npos);
        CHECK(result.cpp1.find("auto x = cpp2::move(that).get();") !=
              std::string::npos);
        CHECK(compile_check(result.cpp1));
    }
    SECTION("a body read of a defaulted member keeps its default a copy") {
        const auto result = translate("{ x := f(that.b); }");
        INFO(result.cpp1);
        REQUIRE_FALSE(result.has_errors());
        CHECK(result.cpp1.find(": a{cpp2::move(that).a}, b{that.b}, id{cpp2::move(that).id}") !=
              std::string::npos);
        CHECK(result.cpp1.find("auto x = f(cpp2::move(that).b);") != std::string::npos);
    }
    SECTION("a last use followed by a generated copy of the same member") {
        const auto result = translate("{ a = f(that.b); }");
        INFO(result.cpp1);
        REQUIRE_FALSE(result.has_errors());
        CHECK(result.cpp1.find(": a{f(that.b)}, b{that.b}, id{cpp2::move(that).id}") !=
              std::string::npos);
    }
}

TEST_CASE("generated memberwise defaults of move functions move",
          "[reflection][special-members][move-that]") {
    const auto result = cppfrontier::translator{}.translate_source(
        "Base: type = {\n"
        "    public s: std::string = ();\n"
        "    operator=: (out this) = { }\n"
        "    operator=: (out this, that) = { }\n"
        "}\n"
        "Widget: type = {\n"
        "    this: Base = ();\n"
        "    a: std::string = ();\n"
        "    b: std::string = ();\n"
        "    operator=: (out this) = { }\n"
        "    operator=: (out this, that) = { }\n"
        "    operator=: (out this, move that) = { }\n"
        "    operator=: (inout this, move that) = { a = that.a; f(that.s); }\n"
        "    f: (s: std::string) = { }\n"
        "}\n");
    INFO(result.cpp1);
    REQUIRE_FALSE(result.has_errors());
    CHECK(result.cpp1.find("Widget::Widget([[maybe_unused]] Widget&& that) noexcept : Base{static_cast<Base&&>(that)}, "
                           "a{cpp2::move(that).a}, b{cpp2::move(that).b}") != std::string::npos);
    CHECK(result.cpp1.find("Widget::Widget([[maybe_unused]] Widget const& that) : Base{static_cast<Base const&>(that)}, "
                           "a{that.a}, b{that.b}") != std::string::npos);
    // A read of a base member keeps the base a copy.
    CHECK(result.cpp1.find("#line 13\n    Base::operator=(static_cast<Base const&>(that)); "
                           "a = that.a; b = cpp2::move(that).b;") != std::string::npos);
    CHECK(result.cpp1.find("f(cpp2::move(that).s);") != std::string::npos);
    CHECK(compile_check(result.cpp1));
}

TEST_CASE("a move generated from an in that function moves at the last use",
          "[reflection][special-members][move-that]") {
    const auto result = cppfrontier::translator{}.translate_source(
        "Widget: type = {\n"
        "    a: std::string = ();\n"
        "    b: std::string = ();\n"
        "    operator=: (out this) = { }\n"
        "    operator=: (out this, that) = { a = that.a; b = that.b; }\n"
        "}\n");
    INFO(result.cpp1);
    REQUIRE_FALSE(result.has_errors());
    CHECK(result.cpp1.find("Widget::Widget([[maybe_unused]] Widget const& that) : a{that.a}, b{that.b}") !=
          std::string::npos);
    CHECK(result.cpp1.find("Widget::Widget([[maybe_unused]] Widget&& that) noexcept : a{that.a}, "
                           "b{cpp2::move(that).b}") != std::string::npos);
    CHECK(result.cpp1.find("    a = that.a; b = that.b;") != std::string::npos);
    CHECK(result.cpp1.find("    a = that.a; b = cpp2::move(that).b;") != std::string::npos);
    // The generated move is not the user's code, so it gets no hint.
    CHECK(std::none_of(result.diagnostics.begin(), result.diagnostics.end(),
        [](const auto& diagnostic) { return diagnostic.code == "member-copied-not-moved"; }));
    CHECK(compile_check(result.cpp1));
}

TEST_CASE("a last use of that moves a reference member through that",
          "[reflection][special-members][move-that]") {
    const auto result = cppfrontier::translator{}.translate_source(
        "Widget: type = {\n"
        "    k: std::string;\n"
        "    r: cpp1_ref<std::string>;\n"
        "    operator=: (out this, inout s: std::string) = { k = s; r = s; }\n"
        "    operator=: (inout this, inout s: std::string) = { k = s; r = _; }\n"
        "    operator=: (out this, move that) = { k = that.k; r = that.r; }\n"
        "}\n");
    INFO(result.cpp1);
    REQUIRE_FALSE(result.has_errors());
    CHECK(result.cpp1.find(": k{that.k}, "
                           "r(cpp2::impl::braced<cpp2::cpp1_ref<std::string>>(cpp2::move(that).r))") !=
          std::string::npos);
    CHECK(compile_check(result.cpp1));
}

TEST_CASE("a converting constructor generates converting assignment",
          "[reflection][special-members][value-set]") {
    const auto result = cppfrontier::translator{}.translate_source(
        "Widget: type = {\n"
        "    value: int = 1;\n"
        "    operator=: (out this, source: int) = { value = source + 4; }\n"
        "}\n");
    INFO(result.cpp1);
    REQUIRE_FALSE(result.has_errors());
    CHECK(result.cpp1.find("auto operator=(cpp2::impl::in<int> source) -> Widget&") !=
          std::string::npos);
    CHECK(result.cpp1.find("value = source + 4;") != std::string::npos);
    CHECK(result.cpp1.find("Widget([[maybe_unused]] Widget&& that) noexcept") == std::string::npos);
    CHECK(compile_check(result.cpp1));
}

TEST_CASE("generated value-set members are marked and not regenerated",
          "[reflection][special-members][value-set][ir]") {
    const auto translation = cppfrontier::translator{}.translate_source(
        "Widget: type = {\n"
        "    value: int = 1;\n"
        "    operator=: (out this, that) = { value = that.value; }\n"
        "}\n");
    REQUIRE_FALSE(translation.has_errors());
    const auto& members = translation.program.declarations.front().members;
    const auto count = [&](auto kind) {
        return std::count_if(members.begin(), members.end(), [&](const auto& member) {
            return member.special_member == kind;
        });
    };
    CHECK(count(cppfrontier::ir_declaration::special_member_kind::copy_constructor) == 1);
    CHECK(count(cppfrontier::ir_declaration::special_member_kind::move_constructor) == 1);
    CHECK(count(cppfrontier::ir_declaration::special_member_kind::copy_assignment) == 1);
    CHECK(count(cppfrontier::ir_declaration::special_member_kind::move_assignment) == 1);
    CHECK(std::count_if(members.begin(), members.end(), [](const auto& member) {
              return member.is_generated;
          }) == 3);
}

TEST_CASE("unsupported metaclasses are diagnosed", "[reflection][metaclass][diagnostics]") {
    const auto result = cppfrontier::translator{}.translate_source(
        "Widget: @frobnicate type = { a: int; b: float; }\n");
    INFO(result.cpp1);
    CHECK(result.has_errors());
    CHECK(std::any_of(result.diagnostics.begin(), result.diagnostics.end(),
        [](const auto& diagnostic) { return diagnostic.code == "unsupported-metaclass"; }));
}

TEST_CASE("that members initialize unassigned members from that", "[reflection][that]") {
    const auto result = cppfrontier::translator{}.translate_source(
        "V: type = {\n"
        "    public x: int = 0;\n"
        "    public y: int = 0;\n"
        "    operator=: (out this) = { }\n"
        "    operator=: (out this, that) = { y = 7; }\n"
        "}\n");
    INFO(result.cpp1);
    REQUIRE_FALSE(result.has_errors());
    CHECK(result.cpp1.find("V([[maybe_unused]] V const& that) : x{that.x}, y{7} {") != std::string::npos);
    CHECK(result.cpp1.find("V([[maybe_unused]] V&& that) noexcept : x{cpp2::move(that).x}, y{7} {") !=
          std::string::npos);
    CHECK(result.cpp1.find("#line 5\n    x = that.x; y = 7; ") != std::string::npos);
    CHECK(compile_check(result.cpp1));
}

TEST_CASE("@basic_value types are copyable and default constructible", "[reflection][basic-value]") {
    const auto result = cppfrontier::translator{}.translate_source(
        "V: @basic_value type = {\n"
        "    public x: int = 0;\n"
        "    operator=: (out this, v: int) = { x = v; }\n"
        "}\n"
        "main: () -> int = { a: V = (); b: V = (3); c := b; a = c; return a.x - 3; }\n");
    INFO(result.cpp1);
    REQUIRE_FALSE(result.has_errors());
    CHECK(result.cpp1.find("V([[maybe_unused]] V const& that) = default;") != std::string::npos);
    CHECK(result.cpp1.find("V() = default;") != std::string::npos);
    CHECK(compile_check(result.cpp1));

    const auto partial = cppfrontier::translator{}.translate_source(
        "V: @value type = { x: int = 0; operator=: (out this, move that) = { } }\n");
    CHECK(std::any_of(partial.diagnostics.begin(), partial.diagnostics.end(),
        [](const auto& diagnostic) { return diagnostic.code == "value-partially-copyable"; }));
}

TEST_CASE("@enum types lower to classes with constexpr enumerators",
          "[reflection][enum][upstream-1316][upstream-1435][upstream-816]") {
    const auto result = cppfrontier::translator{}.translate_source(
        "E: @enum<u8> type = { A; B := 5; C: = 7; D; }\n"
        "Skat: @enum type = { diamonds := 9; hearts; name: (this) -> std::string = to_string(); }\n"
        "main: () -> int = {\n"
        "    colors: std::array<E, 3> = (E::B);\n"
        "    static_assert(std::is_trivial_v<E>);\n"
        "    v: u8 = E::C as u8;\n"
        "    s: Skat = ();\n"
        "    if s.name() != \"diamonds\" || E::from_code(\"E::D\").to_string() != \"D\" { return 1; }\n"
        "    if v == 7 && E::A < E::B && colors[1] == E::A { return 0; } return 1;\n"
        "}\n");
    for (const auto& diagnostic : result.diagnostics) INFO(diagnostic.message);
    INFO(result.cpp1);
    REQUIRE_FALSE(result.has_errors());
    CHECK(result.cpp1.find("private: unsigned char _value;") != std::string::npos);
    CHECK(result.cpp1.find("E() = default;") != std::string::npos);
    CHECK(result.cpp1.find("inline constexpr E E::D {8};") != std::string::npos);
    CHECK(result.cpp1.find(
              "private: signed char _value {cpp2::unchecked_narrow<cpp2::i8>(9)};") !=
          std::string::npos);
    CHECK(result.cpp1.find("Skat() = default;") != std::string::npos);
    CHECK(compile_check(result.cpp1));

    const auto has = [](const std::string& source, std::string_view code) {
        const auto rejected = cppfrontier::translator{}.translate_source(source);
        return std::any_of(rejected.diagnostics.begin(), rejected.diagnostics.end(),
            [&](const auto& diagnostic) { return diagnostic.code == code; });
    };
    CHECK(has("E: @enum type = { }\n", "enum-empty"));
    CHECK(has("E: @enum type = { A: int = 1; }\n", "enum-enumerator-type"));
    CHECK(has("E: @enum type = { A := 1 + 1; B; }\n", "enum-requires-underlying-type"));
    CHECK(has("E: @enum<i32> type = { A := 1 + 1; B; }\n", "enum-enumerator-order"));
}

// Compiles and runs `cpp1`, returning the program's output, or "compile failed: ...".
auto compile_and_run(const std::string& cpp1, const std::string& name) -> std::string {
    const auto scratch = test_support::scratch_dir("cppfrontier-" + name);
    const auto cpp1_path = scratch / (name + ".cpp");
    const auto executable_path = scratch / name;
    test_support::write_file(cpp1_path, cpp1);
    const auto compiler_result = test_support::run_process({CPPFRONTIER_GXX, "-std=c++23", "-I",
        CPPFRONTIER_RUNTIME_INCLUDE, "-o", executable_path.string(), cpp1_path.string()}, scratch,
        std::chrono::seconds{60});
    if (compiler_result.timed_out || compiler_result.exit_status != 0) {
        return "compile failed: " + compiler_result.output;
    }
    return test_support::run_process({executable_path.string()}, scratch,
                                     std::chrono::seconds{10}).output;
}

TEST_CASE("@flag_enum types have power-of-two flags and bitwise operations",
          "[reflection][flag-enum]") {
    const auto result = cppfrontier::translator{}.translate_source(
        "file_attributes: @flag_enum<u8> type = {\n"
        "    cached;\n"
        "    current;\n"
        "    obsolete;\n"
        "    cached_and_current := cached | current;\n"
        "}\n"
        "big: @flag_enum type = { a; b := 256; }\n"
        "janus: @enum type = {\n"
        "    past;\n"
        "    future;\n"
        "    flip: (inout this) == { if this == past { this = future; } else { this = past; } }\n"
        "}\n"
        "main: () = {\n"
        "    j := janus::past;\n"
        "    j.flip();\n"
        "    std::cout << j.to_string();\n"
        "    f: file_attributes = file_attributes::cached_and_current;\n"
        "    f &= file_attributes::cached | file_attributes::obsolete;\n"
        "    std::cout << f.to_string() << (f.get_raw_value() as int) << \"\\n\";\n"
        "    f.clear(f);\n"
        "    std::cout << f.to_string() << f.to_code() << \"\\n\";\n"
        "    f.set(file_attributes::current | file_attributes::obsolete);\n"
        "    std::cout << f.to_code() << f.has(file_attributes::current)"
        " << (f ^ file_attributes::obsolete).to_string() << \"\\n\";\n"
        "    g := file_attributes::from_code(\"(file_attributes::cached | file_attributes::obsolete)\");\n"
        "    std::cout << file_attributes::from_string(\"cached_and_current\").to_string()"
        " << g.to_string() << sizeof(big) << \"\\n\";\n"
        "}\n");
    for (const auto& diagnostic : result.diagnostics) INFO(diagnostic.message);
    INFO(result.cpp1);
    REQUIRE_FALSE(result.has_errors());
    CHECK(result.cpp1.find("inline constexpr file_attributes file_attributes::obsolete {4};") !=
          std::string::npos);
    CHECK(result.cpp1.find("inline constexpr file_attributes file_attributes::none {0};") !=
          std::string::npos);
    CHECK(result.cpp1.find("private: unsigned short _value;") != std::string::npos);
    CHECK(result.cpp1.find("constexpr auto flip()& -> void") != std::string::npos);
    CHECK(compile_and_run(result.cpp1, "flag-enum") ==
          "future(cached)1\n(none)(none)\n(file_attributes::current | file_attributes::obsolete)1"
          "(current)\n(cached, current, cached_and_current)(cached, obsolete)2\n");

    const auto has = [](const std::string& source, std::string_view code) {
        const auto rejected = cppfrontier::translator{}.translate_source(source);
        return std::any_of(rejected.diagnostics.begin(), rejected.diagnostics.end(),
            [&](const auto& diagnostic) { return diagnostic.code == code; });
    };
    CHECK(has("E: @flag_enum type = { a; none; }\n", "metafunction-reserved-name"));
    CHECK(has("E: @flag_enum type = { a; has; }\n", "metafunction-reserved-name"));
    CHECK(has("E: @enum type = { a; operator=: (out this) = { } }\n", "enum-reserved-name"));
    CHECK(has("E: @enum type = { a; operator=: (out this, i: int) = { } }\n",
              "enum-reserved-name"));
    CHECK(has("E: @flag_enum type = { }\n", "enum-empty"));
}

TEST_CASE("@union types hold one alternative at a time", "[reflection][union]") {
    const auto result = cppfrontier::translator{}.translate_source(
        "name_or_number: @union type = {\n"
        "    name: std::string;\n"
        "    num : i32;\n"
        "}\n"
        "name_or_other: @union <T:type> type = {\n"
        "    name  : std::string;\n"
        "    other : T;\n"
        "    to_string: (this) -> std::string = {\n"
        "        if is_name() { return name(); }\n"
        "        else if is_other() { return other() as std::string; }\n"
        "        else { return \"invalid value\"; }\n"
        "    }\n"
        "}\n"
        "main: () = {\n"
        "    x: name_or_number = ();\n"
        "    std::cout << x.is_name() << x.is_num();\n"
        "    x.set_name(\"xyzzy\", 3u);\n"
        "    y := x;\n"
        "    x.set_num(5);\n"
        "    z: name_or_number = (move y);\n"
        "    y = x;\n"
        "    std::cout << z.name() << x.num() << y.num();\n"
        "    val: name_or_other<int> = ();\n"
        "    val.set_other(42);\n"
        "    std::cout << val.to_string() << \"\\n\";\n"
        "}\n");
    for (const auto& diagnostic : result.diagnostics) INFO(diagnostic.message);
    INFO(result.cpp1);
    REQUIRE_FALSE(result.has_errors());
    CHECK(result.cpp1.find("_discriminator {-1};") != std::string::npos);
    CHECK(compile_and_run(result.cpp1, "union") == "00xyz5542\n");

    const auto has = [](const std::string& source, std::string_view code) {
        const auto rejected = cppfrontier::translator{}.translate_source(source);
        return std::any_of(rejected.diagnostics.begin(), rejected.diagnostics.end(),
            [&](const auto& diagnostic) { return diagnostic.code == code; });
    };
    CHECK(has("U: @union type = { private a: int; }\n", "union-alternative-access"));
    CHECK(has("U: @union type = { is_a: int; }\n", "union-alternative-name"));
    CHECK(has("U: @union type = { a: int; set_a: type == int; }\n", "metafunction-reserved-name"));
    // A function is no alternative, so its name may start with 'is_' or 'set_'.
    CHECK_FALSE(cppfrontier::translator{}.translate_source(
        "U: @union type = { a: int; is_small: (this) -> bool = is_a() && a() < 10; "
        "set_zero: (inout this) = set_a(0); }\n").has_errors());
    CHECK(has("U: @union type = { a: int = 1; }\n", "union-alternative-initializer"));
    CHECK(has("U: @union type = { }\n", "union-empty"));
    CHECK(has("U: @union type = { _: int; b: double; }\n", "union-anonymous-alternative"));

    // A repeated alternative is reported at its second declaration.
    const auto duplicate = cppfrontier::translator{}.translate_source(
        "U: @union type = { a: int; a: double; }\nmain: () = { }\n");
    REQUIRE(duplicate.diagnostics.size() == 1);
    CHECK(duplicate.diagnostics.front().code == "union-duplicate-alternative");
    CHECK(duplicate.diagnostics.front().message == "'a' is already an alternative of U");
    CHECK(duplicate.diagnostics.front().span.begin.column == 28);
}

TEST_CASE("@union moves move the alternative", "[reflection][union]") {
    const auto result = cppfrontier::translator{}.translate_source(
        "U: @union type = { name: std::string; num: i32; }\n"
        "main: () = {\n"
        "    a: U = ();\n"
        "    a.set_name(\"a string longer than the small buffer\");\n"
        "    b: U = (move a);\n"
        "    c: U = ();\n"
        "    c = (move b);\n"
        "    arr: std::array<U, 2> = ();\n"
        "    std::cout << a.name().size() << b.name().size() << c.name().size()"
        " << arr[0].is_name() << std::is_trivially_copyable_v<U>;\n"
        "}\n");
    for (const auto& diagnostic : result.diagnostics) INFO(diagnostic.message);
    INFO(result.cpp1);
    REQUIRE_FALSE(result.has_errors());
    CHECK(compile_and_run(result.cpp1, "union-move") == "003700");
}

TEST_CASE("@union makes a new alternative before it destroys the old one", "[reflection][union]") {
    const auto result = cppfrontier::translator{}.translate_source(
        "U: @union type = { s: std::string; v: std::vector<char>; t: std::string; }\n"
        "M: @union <T: type> type = { p: std::unique_ptr<T>; n: int; }\n"
        "main: () = {\n"
        "    u: U = ();\n"
        "    u.set_s(\"a string longer than the small buffer\");\n"
        "    u.set_v(u.s().begin(), u.s().end());\n"
        "    std::cout << u.v().size() << \" \";\n"
        "    u.set_s(\"another string longer than the small buffer\");\n"
        "    u.set_t(u.s());\n"
        "    std::cout << u.t().size() << \" \";\n"
        "    m: M<int> = ();\n"
        "    m.set_n(1);\n"
        "    m.set_p(new<int>(m.n() + 1));\n"
        "    std::cout << m.p()*;\n"
        "}\n");
    for (const auto& diagnostic : result.diagnostics) INFO(diagnostic.message);
    INFO(result.cpp1);
    REQUIRE_FALSE(result.has_errors());
    // The accessors reach the alternative through `std::launder`.
    CHECK(result.cpp1.find("std::launder(reinterpret_cast<std::string const*>(&(_storage)))") != std::string::npos);
    CHECK(compile_and_run(result.cpp1, "union-replace") == "37 43 2");
}

TEST_CASE("base types are initialized, copied, and assigned", "[reflection][bases][upstream-422]") {
    const auto source = std::string{
        "base: type = {\n"
        "    public x: i32 = -1;\n"
        "    operator=: (out this) = { }\n"
        "    operator=: (out this, y: i32) = x = y;\n"
        "    operator=: (out this, that) = { }\n"
        "}\n"
        "derived: type = { this: base = 42; }\n"
        "named: type = {\n"
        "    this: base = 1;\n"
        "    public tag: i32 = 5;\n"
        "    operator=: (out this, v: i32) = { base = v * 2; tag = v; }\n"
        "    operator=: (out this, that) = { }\n"
        "}\n"
        "main: () -> int = {\n"
        "    d: derived = ();\n"
        "    n: named = (3);\n"
        "    c := n;\n"
        "    c = named(4);\n"
        "    if d.x == 42 && c.x == 8 && c.tag == 4 { return 0; } return 1;\n"
        "}\n"};
    const auto result = cppfrontier::translator{}.translate_source(source);
    for (const auto& diagnostic : result.diagnostics) INFO(diagnostic.message);
    INFO(result.cpp1);
    REQUIRE_FALSE(result.has_errors());
    CHECK(result.cpp1.find("struct derived : public base {") != std::string::npos);
    CHECK(result.cpp1.find("derived() : base{42} { }") != std::string::npos);
    CHECK(result.cpp1.find("named(cpp2::impl::in<int> v) : base{v * 2}, tag{v} {") !=
          std::string::npos);
    CHECK(result.cpp1.find("named([[maybe_unused]] named const& that) : base{static_cast<base const&>(that)}, tag{that.tag} {") !=
          std::string::npos);
    CHECK(result.cpp1.find("operator=(cpp2::impl::in<int> v) -> named&") == std::string::npos);
    CHECK(result.cpp1.find("auto operator=([[maybe_unused]] named&& that) noexcept -> named& = default;") !=
          std::string::npos);
    CHECK(compile_check(result.cpp1));
}

TEST_CASE("a helper base compares as its member only where the type defaults a comparison",
          "[reflection][bases][hunt]") {
    // Clang warns on a defaulted comparison that is deleted, as for a member
    // without one.
    const auto result = cppfrontier::translator{}.translate_source(
        "x: @ordered type = { }\n"
        "y: @ordered type = {\n"
        "    public a: int = 0;\n"
        "    this: x = ();\n"
        "}\n"
        "m: type = { operator=: (out this) = { } }\n"
        "z: type = {\n"
        "    public c: m = ();\n"
        "    this: x = ();\n"
        "}\n");
    INFO(result.cpp1);
    REQUIRE_FALSE(result.has_errors());
    CHECK(result.cpp1.find("struct __cpp2_y_a_as_base { int a; auto operator<=>(__cpp2_y_a_as_base "
                           "const&) const = default; };") != std::string::npos);
    CHECK(result.cpp1.find("struct __cpp2_z_c_as_base { m c; };") != std::string::npos);
}

TEST_CASE("data members before a base live in helper bases",
          "[reflection][bases][upstream-372][upstream-373]") {
    const auto result = cppfrontier::translator{}.translate_source(
        "x: type = {\n"
        "    public a: int = 1;\n"
        "    operator=: (out this) = { }\n"
        "    operator=: (out this, that) = { }\n"
        "}\n"
        "y: type = {\n"
        "    public a: int = 0;\n"
        "    this: x = ();\n"
        "    operator=: (out this, v: int) = { a = v; x = (); }\n"
        "}\n"
        "main: () -> int = { return y(2).a - 2; }\n");
    for (const auto& diagnostic : result.diagnostics) INFO(diagnostic.message);
    INFO(result.cpp1);
    REQUIRE_FALSE(result.has_errors());
    CHECK(result.cpp1.find("struct __cpp2_y_a_as_base { int a; };\n"
                           "struct y : public __cpp2_y_a_as_base\n, public x\n#line 7\n{") != std::string::npos);
    CHECK(result.cpp1.find("{ using __cpp2_y_a_as_base::a;") != std::string::npos);
    CHECK(result.cpp1.find("y(cpp2::impl::in<int> v) : __cpp2_y_a_as_base{int{v}}, x{} {") !=
          std::string::npos);
    CHECK(result.cpp1.find("operator=(cpp2::impl::in<int> v)") == std::string::npos);
    CHECK(compile_check(result.cpp1));

    const auto has = [](const std::string& source, std::string_view code) {
        const auto rejected = cppfrontier::translator{}.translate_source(source);
        return std::any_of(rejected.diagnostics.begin(), rejected.diagnostics.end(),
            [&](const auto& diagnostic) { return diagnostic.code == code; });
    };
    CHECK(has("b: type = { }\nd: type = { private this: b; }\n", "non-public-base"));
    CHECK(has("d: type = { this: _ = 1; }\n", "deduced-base"));
    CHECK(has("b: type = { }\nd: type = { this := b(); }\n", "deduced-base"));
    CHECK(has("d: type = { this: dur; dur: type == int; }\n", "base-names-member-type"));
    CHECK(has("d: type = { this: std::vector<dur>; dur: type == int; }\n",
              "base-names-member-type"));
    // Nor through the type's own name, but another scope's name does not.
    CHECK(has("d: type = { this: d::dur; dur: type == int; }\n", "base-names-member-type"));
    CHECK(has("n: namespace = { d: <T> type = { this: ::n::d<T>::dur; dur: type = { } } }\n",
              "base-names-member-type"));
    CHECK_FALSE(has("o: namespace = { d: type = { dur: type = { } } }\n"
                    "n: namespace = { d: type = { this: o::d::dur; dur: type = { } } }\n",
                    "base-names-member-type"));
    // A qualified name does not name the member type.
    CHECK_FALSE(has("n: namespace = { dur: type = { } }\n"
                    "d: type = { this: n::dur; dur: type == int; }\n",
                    "base-names-member-type"));
    // A data member before a base is held in a base too.
    CHECK(has("b: type = { }\nd: type = { inner: type = { } m: std::vector<inner> = (); this: b; }\n",
              "base-names-member-type"));
    CHECK(has("b: type = { }\nd: <T> type = { dur: type == T; m: dur = (); this: b; }\n",
              "base-names-member-type"));
    CHECK_FALSE(has("b: type = { }\nd: type = { inner: type = { } this: b; m: inner = (); }\n",
                    "base-names-member-type"));
}

TEST_CASE("virtual functions, interfaces, and polymorphic bases",
          "[reflection][virtual][interface]") {
    const auto result = cppfrontier::translator{}.translate_source(
        "Human: @interface type = { speak: (this) -> std::string; }\n"
        "N: namespace = {\n"
        "    Machine: @polymorphic_base <I: int> type = {\n"
        "        operator=: (out this, _: std::string) = { }\n"
        "        work: (virtual this) -> int;\n"
        "        rank: (virtual this) -> int = I;\n"
        "    }\n"
        "}\n"
        "Cyborg: type = {\n"
        "    this: Human = ();\n"
        "    this: N::Machine<99>;\n"
        "    operator=: (out this, n: std::string) = { N::Machine<99> = n; }\n"
        "    speak: (override this) -> std::string = \"hi\";\n"
        "    work: (final this) -> int = 7;\n"
        "    operator=: (move this) = std::cout << \"bye\";\n"
        "}\n"
        "check: (h: Human, m: N::Machine<99>) -> bool = h.speak() == \"hi\" && m.work() == 7;\n"
        "main: () -> int = { c: Cyborg = (\"x\"); if check(c, c) { return 0; } return 1; }\n");
    for (const auto& diagnostic : result.diagnostics) INFO(diagnostic.message);
    INFO(result.cpp1);
    REQUIRE_FALSE(result.has_errors());
    CHECK(result.cpp1.find("virtual auto speak() const -> std::string = 0;") != std::string::npos);
    CHECK(result.cpp1.find("protected: Human([[maybe_unused]] Human const& that)") != std::string::npos);
    CHECK(result.cpp1.find("virtual ~Human() noexcept = default;") != std::string::npos);
    CHECK(result.cpp1.find("virtual auto work() const -> int = 0;") != std::string::npos);
    CHECK(result.cpp1.find("virtual auto rank() const -> int;") != std::string::npos);
    CHECK(result.cpp1.find("template<int I> [[nodiscard]] auto Machine<I>::rank() const -> int { return I; }") !=
          std::string::npos);
    CHECK(result.cpp1.find("virtual ~Machine() noexcept = default;") != std::string::npos);
    CHECK(result.cpp1.find("auto speak() const -> std::string override") != std::string::npos);
    CHECK(result.cpp1.find("auto work() const -> int final") != std::string::npos);
    CHECK(result.cpp1.find("~Cyborg() noexcept { std::cout << \"bye\"; }") != std::string::npos);
    CHECK(compile_check(result.cpp1));

    const auto has = [](const std::string& source, std::string_view code) {
        const auto rejected = cppfrontier::translator{}.translate_source(source);
        return std::any_of(rejected.diagnostics.begin(), rejected.diagnostics.end(),
            [&](const auto& diagnostic) { return diagnostic.code == code; });
    };
    CHECK(has("I: @interface type = { x: int = 0; }\n", "interface-data-member"));
    // A base is not a data object.
    CHECK_FALSE(has("A: @interface type = { f: (this); }\nI: @interface type = { this: A; }\n",
                    "interface-data-member"));
    CHECK(has("A: @interface type = { f: (this); }\n"
              "I: @interface type = { this: A; x: int = 0; }\n", "interface-data-member"));
    CHECK(has("I: @interface type = { f: (this) = { } }\n", "interface-function-body"));
    CHECK(has("B: @polymorphic_base type = { operator=: (move this) = { } }\n",
              "polymorphic-base-destructor"));
    CHECK(has("B: @polymorphic_base type = { operator=: (out this, that) = { } }\n",
              "polymorphic-base-copy-or-move"));
    CHECK(has("B: @polymorphic_base type = { operator=: (inout this, move that) = { } }\n",
              "polymorphic-base-copy-or-move"));
    CHECK(has("I: @interface type = { operator=: (out this, that); }\n",
              "interface-copy-or-move"));
    CHECK(has("f: (virtual x: int) = { }\n", "invalid-this-specifier"));
    for (const auto* source : {
             "B: type = { f: (virtual this) -> (a: int, b: int) = { a = 1; b = 2; } }\n",
             "B: type = { f: (override this) -> (a: int) = { a = 1; } }\n",
             "B: type = { f: (final this) -> (a: int) = { a = 1; } }\n",
             "I: @interface type = { f: (this) -> (a: int, b: int); }\n"}) {
        INFO(source);
        CHECK(has(source, "virtual-named-returns"));
    }
    CHECK_FALSE(has("B: @polymorphic_base type = { f: (this) -> (a: int) = { a = 1; } }\n",
                    "virtual-named-returns"));
    for (const auto* source : {
             "B: type = { f: (virtual this, x: int) pre(x > 0); }\n",
             "I: @interface type = { f: (this, x: int) post(x > 0); }\n",
             "E: type = { operator==: (this, that) -> bool pre(true); }\n"}) {
        INFO(source);
        CHECK(has(source, "contract-without-body"));
    }
    CHECK_FALSE(has("B: type = { f: (virtual this, x: int) pre(x > 0) = { } }\n",
                    "contract-without-body"));
}

TEST_CASE("A generated virtual destructor is on its type's last line", "[hunt][metafunction]") {
    const auto result = cppfrontier::translator{}.translate_source(
        "outer: type = {\n"
        "    inner: type = {\n"
        "        f: (virtual this) -> int = 1;\n"
        "\n"
        "\n"
        "        operator=: (out this) = { }\n"
        "        operator=: (out this, that) = { }\n"
        "    }\n"
        "    h: () -> int = 3;\n"
        "}\n"
        "main: () -> int = outer::h() - 3;\n");
    for (const auto& diagnostic : result.diagnostics) INFO(diagnostic.message);
    INFO(result.cpp1);
    REQUIRE_FALSE(result.has_errors());
    // The next member follows without padding from the type's first line.
    CHECK(result.cpp1.find("noexcept -> inner& = default;\nvirtual ~inner() noexcept = default;\n};\n"
                           "#line 9\n[[nodiscard]] static auto h()") != std::string::npos);
    CHECK(compile_check(result.cpp1));
}

TEST_CASE("ordering metafunctions add a defaulted operator<=>", "[reflection][ordering]") {
    const auto result = cppfrontier::translator{}.translate_source(
        "a: @ordered type = { v: int = 0; }\n"
        "b: @weakly_ordered type = { v: int = 0; }\n"
        "c: @partially_ordered type = { v: double = 0; }\n"
        "d: @weakly_ordered_value type = { v: int = 0; operator=: (out this, i: int) = { v = i; } }\n"
        "e: @partially_ordered_value type = { v: int = 0; }\n"
        "f: @value type = { v: int = 0; }\n"
        "g: @ordered type = { v: int = 0; operator<=>: (this, that) -> std::strong_ordering; }\n"
        "main: () -> int = { x: d = 1; y: d = 2; return (x < y && e() == e() && f() <= f()) as int; }\n");
    for (const auto& diagnostic : result.diagnostics) INFO(diagnostic.message);
    INFO(result.cpp1);
    REQUIRE_FALSE(result.has_errors());
    CHECK(result.cpp1.find("auto operator<=>([[maybe_unused]] a const& that) const& -> std::strong_ordering = default;") !=
          std::string::npos);
    CHECK(result.cpp1.find("-> std::weak_ordering = default;") != std::string::npos);
    CHECK(result.cpp1.find("auto operator<=>([[maybe_unused]] e const& that) const& -> std::partial_ordering = default;") !=
          std::string::npos);
    CHECK(result.cpp1.find("auto operator<=>([[maybe_unused]] f const& that) const& -> std::strong_ordering = default;") !=
          std::string::npos);
    CHECK(count_occurrences(result.cpp1, "([[maybe_unused]] g const& that) const& -> std::strong_ordering = default;") == 1);
    CHECK(result.cpp1.find("d([[maybe_unused]] d const& that)") != std::string::npos);
    CHECK(compile_check(result.cpp1));

    const auto rejected = cppfrontier::translator{}.translate_source(
        "a: @weakly_ordered type = { operator<=>: (this, that) -> std::strong_ordering; }\n");
    REQUIRE(rejected.has_errors());
    CHECK(rejected.diagnostics.front().message == "operator<=> must return std::weak_ordering");
}

TEST_CASE("@hashable combines member hashes", "[reflection][hashable]") {
    const auto result = cppfrontier::translator{}.translate_source(
        "base: @struct @hashable type = { h: i32; }\n"
        "mystruct: @struct @hashable type = {\n"
        "    this: base = (1);\n"
        "    i: i32;\n"
        "    j: std::string;\n"
        "}\n"
        "main: () = { x: mystruct = (2, \"three\"); std::cout << x.hash() << x.h; }\n");
    for (const auto& diagnostic : result.diagnostics) INFO(diagnostic.message);
    INFO(result.cpp1);
    REQUIRE_FALSE(result.has_errors());
    CHECK(result.cpp1.find("auto hash() const& -> std::size_t") != std::string::npos);
    // Each generated statement is on the type's line.
    CHECK(result.cpp1.find("cpp2::hash_combine(ret, base::hash());\n#line 2\n"
                           "    cpp2::hash_combine(ret, std::hash<cpp2::i32>()((*this).i));\n#line 2\n"
                           "    cpp2::hash_combine(ret, std::hash<std::string>()((*this).j));\n#line 2\n"
                           "    return ret;") != std::string::npos);
    CHECK(result.cpp1.find(": base{1}") != std::string::npos);
    CHECK(compile_check(result.cpp1));

    const auto rejected = cppfrontier::translator{}.translate_source(
        "a: @hashable type = { f: (this) = { } }\n");
    REQUIRE(rejected.has_errors());
    CHECK(rejected.diagnostics.front().message ==
          "a hashable type must have at least one data member");
}

TEST_CASE("@print pretty-prints the type", "[reflection][print]") {
    const auto result = cppfrontier::translator{}.translate_source(
        "t: @print type = {\n    x: int = 1;\n}\nu: type = { }\n");
    REQUIRE_FALSE(result.has_errors());
    CHECK(result.printed == "\n\nt:/* @print */ type = \n{\n    x: int = 1;\n}\n");
    CHECK(result.cpp1.find("@print") == std::string::npos);

    const auto rejected = cppfrontier::translator{}.translate_source(
        "t: @print type = { n: namespace = { } }\n");
    CHECK(rejected.printed.empty());
}

TEST_CASE("@print shows the message of a requires clause", "[reflection][print]") {
    const auto result = cppfrontier::translator{}.translate_source(
        "t: @print type = {\n    f: <T> (this, x: T) requires C<T> else \"a \\\"C\\\"\" = { }\n}\n");
    INFO(result.printed);
    CHECK(result.printed.find(" requires (C<T>) else \"a \\\"C\\\"\"") != std::string::npos);
}

TEST_CASE("@print shows the members the metafunctions generate", "[reflection][print][hunt]") {
    const auto result = cppfrontier::translator{}.translate_source(
        "pt: @value @print type = {\n    public x: int = 0;\n}\n");
    REQUIRE_FALSE(result.has_errors());
    INFO(result.printed);
    CHECK(result.printed.find("    operator<=>:(\n        in this, \n        in that, \n    ) -> "
                              "move std::strong_ordering;\n") != std::string::npos);
    CHECK(result.printed.find("    operator=:(\n        out this, \n        in that, \n    ) = \n"
                              "    {\n    }\n") != std::string::npos);
    CHECK(result.printed.find("    operator=:(out this, ) = \n    {\n    }\n") != std::string::npos);
}

TEST_CASE("@print shows the hash @hashable generates", "[reflection][print][hunt]") {
    const auto result = cppfrontier::translator{}.translate_source(
        "b: @hashable type = { public z: int = 0; }\n"
        "t: @hashable @print type = {\n    this: b = ();\n    public a: int = 1;\n}\n");
    REQUIRE_FALSE(result.has_errors());
    INFO(result.printed);
    CHECK(result.printed.find("    hash:(in this, ) -> move std::size_t = \n    {\n"
                              "        ret: std::size_t = 0;\n"
                              "        cpp2::hash_combine(ret, b::hash());\n"
                              "        cpp2::hash_combine(ret, std::hash<int>()(this.a));\n"
                              "        return ret;\n    }\n") != std::string::npos);
}

TEST_CASE("a totally ordered @value type warns of a floating-point member",
          "[reflection][ordered][hunt]") {
    const auto result = cppfrontier::translator{}.translate_source(
        "v: @value type = {\n    public n: int = 0;\n    public d: double = 0;\n}\n"
        "w: @partially_ordered_value type = { public d: double = 0; }\n");
    REQUIRE_FALSE(result.has_errors());
    REQUIRE(result.diagnostics.size() == 1);
    CHECK(result.diagnostics.front().code == "ordered-floating-member");
    CHECK(result.diagnostics.front().span.begin.line == 3);
    CHECK(result.diagnostics.front().message ==
          "'d' is a double, which is only partially ordered, so the memberwise operator<=> of "
          "this @value type is deleted - use @partially_ordered_value, or write operator<=>");
}

TEST_CASE("a totally ordered type warns of a member that holds a floating-point value",
          "[reflection][ordered][hunt]") {
    const auto result = cppfrontier::translator{}.translate_source(
        "a: @value type = { public x: std::pair<double, int> = (); }\n"
        "b: @ordered type = { public t: std::tuple<int, float> = (); }\n"
        "c: @value type = { public o: std::optional<double> = (); }\n"
        "d: @weakly_ordered type = { public a: std::array<f64, 2> = (); }\n"
        "e: @value type = { public v: std::variant<int, double> = (); }\n"
        "f: @value type = { public h: holder = (); }\n"
        "holder: @value type = { public i: inner = (); }\n"
        "inner: @partially_ordered type = { public n: int = 0; }\n"
        "own: @value type = {\n"
        "    public d: double = 0;\n"
        "    operator<=>: (this, that) -> std::strong_ordering = std::strong_ordering::equal;\n"
        "}\n"
        "g: @value type = { public o: own = (); public p: std::pair<int, int> = (); }\n"
        "real: type == double;\n"
        "box: @value type = { inner_real: type == real; public r: std::pair<inner_real, int> = (); }\n"
        "h: @ordered type = { public r: real = 0; }\n");
    REQUIRE_FALSE(result.has_errors());
    auto lines = std::vector<std::uint32_t>{};
    for (const auto& diagnostic : result.diagnostics) {
        CHECK(diagnostic.code == "ordered-floating-member");
        lines.push_back(diagnostic.span.begin.line);
    }
    std::ranges::sort(lines);
    CHECK(lines == std::vector<std::uint32_t>{1, 2, 3, 4, 5, 6, 7, 15, 16});
}

TEST_CASE("a totally ordered type warns of a standard container of floating-point values",
          "[reflection][ordered][hunt]") {
    const auto result = cppfrontier::translator{}.translate_source(
        "a: @value type = { public x: longdouble = 0; }\n"
        "b: @value type = { public x: std::float64_t = 0; }\n"
        "c: @value type = { public v: std::vector<double> = (); }\n"
        "d: @ordered type = { public m: std::map<int, float> = (); }\n"
        "e: @ordered type = { public s: std::set<std::pair<int, double>> = (); }\n"
        "f: @ordered type = { public q: std::stack<double> = (); }\n"
        "g: @ordered type = { public v: std::vector<int> = (); }\n"
        "h: @ordered type = { public m: std::map<int, int, real_less> = (); }\n"
        "real_less: @partially_ordered type = {\n"
        "    public n: int = 0;\n"
        "    operator(): (this, a: int, b: int) -> bool = a < b;\n"
        "}\n");
    REQUIRE_FALSE(result.has_errors());
    auto lines = std::vector<std::uint32_t>{};
    for (const auto& diagnostic : result.diagnostics) {
        CHECK(diagnostic.code == "ordered-floating-member");
        lines.push_back(diagnostic.span.begin.line);
    }
    std::ranges::sort(lines);
    CHECK(lines == std::vector<std::uint32_t>{1, 2, 3, 4, 5, 6});
}

TEST_CASE("a type template holds a floating-point value as its arguments do",
          "[reflection][ordered][hunt]") {
    const auto result = cppfrontier::translator{}.translate_source(
        "box: @value <T: type> type = { public v: T = (); }\n"
        "pr: @value <T: type, U: type = double> type = { public a: T = (); public b: U = (); }\n"
        "node: @value <T: type> type = {\n"
        "    public v: T = ();\n"
        "    public kids: std::vector<node<T>> = ();\n"
        "}\n"
        "ta: @value type = { public b: box<double> = (); }\n"
        "tb: @ordered type = { public b: box<int> = (); }\n"
        "tc: @ordered type = { public b: box<box<float>> = (); }\n"
        "td: @ordered type = { public p: pr<int> = (); }\n"
        "te: @ordered type = { public p: pr<int, int> = (); }\n"
        "tf: @ordered type = { public t: node<int> = (); }\n"
        "tg: @ordered type = { public t: node<double> = (); }\n");
    REQUIRE_FALSE(result.has_errors());
    auto lines = std::vector<std::uint32_t>{};
    for (const auto& diagnostic : result.diagnostics) {
        CHECK(diagnostic.code == "ordered-floating-member");
        lines.push_back(diagnostic.span.begin.line);
    }
    std::ranges::sort(lines);
    CHECK(lines == std::vector<std::uint32_t>{7, 9, 10, 13});
}

TEST_CASE("a type nested in a type template holds a floating-point value as its arguments do",
          "[reflection][ordered][hunt]") {
    const auto result = cppfrontier::translator{}.translate_source(
        "outer: @value <T: type> type = {\n"
        "    inner: @value type = { public v: T = (); }\n"
        "    in2: @value <U: type> type = { public u: U = (); public t: T = (); }\n"
        "    public i: inner = ();\n"
        "}\n"
        "wrap: @value <T: type> type = { public o: outer<T> = (); }\n"
        "a: @ordered type = { public x: outer<double> = (); }\n"
        "b: @ordered type = { public x: outer<double>::inner = (); }\n"
        "c: @ordered type = { public x: outer<int>::in2<double> = (); }\n"
        "d: @ordered type = { public x: outer<double>::in2<int> = (); }\n"
        "e: @ordered type = { public x: wrap<float> = (); }\n"
        "f: @ordered type = { public x: outer<int> = (); }\n"
        "g: @ordered type = { public x: outer<int>::in2<int> = (); }\n"
        "h: @ordered type = { public x: outer<int>::inner = (); }\n");
    REQUIRE_FALSE(result.has_errors());
    auto lines = std::vector<std::uint32_t>{};
    for (const auto& diagnostic : result.diagnostics) {
        CHECK(diagnostic.code == "ordered-floating-member");
        lines.push_back(diagnostic.span.begin.line);
    }
    std::ranges::sort(lines);
    CHECK(lines == std::vector<std::uint32_t>{7, 8, 9, 10, 11});
}

TEST_CASE("an alias template holds a floating-point value as its arguments do",
          "[reflection][ordered][hunt]") {
    const auto result = cppfrontier::translator{}.translate_source(
        "vec2: <T: type> type == std::pair<T, T>;\n"
        "pair_with: <T: type, U: type = double> type == std::pair<T, U>;\n"
        "many: <Ts...: type> type == std::tuple<Ts...>;\n"
        "same: <T: type> type == T;\n"
        "a: @ordered type = { public v: vec2<double> = (); }\n"
        "b: @ordered type = { public v: vec2<int> = (); }\n"
        "c: @ordered type = { public v: pair_with<int> = (); }\n"
        "d: @ordered type = { public v: pair_with<int, int> = (); }\n"
        "e: @ordered type = { public v: many<int, float> = (); }\n"
        "f: @ordered type = { public v: many<int, int> = (); }\n"
        "g: @ordered type = { public v: same<vec2<f32>> = (); }\n"
        "h: @ordered type = { real: type == double; public v: same<real> = (); }\n");
    REQUIRE_FALSE(result.has_errors());
    auto lines = std::vector<std::uint32_t>{};
    for (const auto& diagnostic : result.diagnostics) {
        CHECK(diagnostic.code == "ordered-floating-member");
        lines.push_back(diagnostic.span.begin.line);
    }
    std::ranges::sort(lines);
    CHECK(lines == std::vector<std::uint32_t>{5, 7, 9, 11, 12});
}

TEST_CASE("a @struct with a base takes only values its members brace-initialize from",
          "[reflection][struct][hunt]") {
    const auto result = cppfrontier::translator{}.translate_source(
        "B: type = { public k: int = 0; }\n"
        "S: @struct type = {\n    this: B = ();\n    d: double;\n    n: int;\n}\n"
        "static_assert(!std::is_constructible_v<S, int, int>);\n"
        "static_assert(std::is_constructible_v<S, double, short>);\n");
    INFO(result.cpp1);
    REQUIRE_FALSE(result.has_errors());
    CHECK(result.cpp1.find("requires { std::type_identity_t<double>{CPP2_FORWARD(d_)}; }") !=
          std::string::npos);
    CHECK(compile_check(result.cpp1));
}

TEST_CASE("@print leaves out the written members a metafunction replaces",
          "[reflection][print][hunt]") {
    const auto result = cppfrontier::translator{}.translate_source(
        "e: @enum @print type = { a; b := 4; }\n"
        "u: @print @union type = { i: int; f: (this) -> int = 1; s: std::string; }\n");
    REQUIRE_FALSE(result.has_errors());
    INFO(result.printed);
    CHECK(result.printed.find("a: _;") == std::string::npos);
    CHECK(result.printed.find("b: _ = 4;") == std::string::npos);
    CHECK(result.printed.find("    a: e == 0;\n") != std::string::npos);
    CHECK(result.printed.find("i: int;") == std::string::npos);
    CHECK(result.printed.find("s: std::string;") == std::string::npos);
    CHECK(result.printed.find("{\n    f:(in this, ) -> move int = 1;\n\n    _storage:") !=
          std::string::npos);
}

TEST_CASE("@print shows the members metafunctions generate for a nested type",
          "[reflection][print][hunt]") {
    const auto result = cppfrontier::translator{}.translate_source(
        "o: @print type = {\n"
        "    e: @enum type = { a; b := 4; }\n"
        "    v: @value type = { public x: int = 0; }\n"
        "}\n");
    REQUIRE_FALSE(result.has_errors());
    INFO(result.printed);
    CHECK(result.printed.find("a: _;") == std::string::npos);
    CHECK(result.printed.find("        a: e == 0;\n") != std::string::npos);
    CHECK(result.printed.find("        b: e == 4;\n") != std::string::npos);
    CHECK(result.printed.find("to_string:(in this, ) -> move std::string") != std::string::npos);
    CHECK(result.printed.find("    v:/* @value */ type = \n    {\n        public x: int = 0;\n\n"
                              "        operator<=>:") != std::string::npos);
}

TEST_CASE("@print shows metafunction arguments apart from template parameters",
          "[reflection][print][hunt]") {
    const auto result = cppfrontier::translator{}.translate_source(
        "s: @struct<noforward> @print type = { x: int = 0; }\n"
        "b: @print @value <T: type> type = { x: T = (); }\n");
    REQUIRE_FALSE(result.has_errors());
    INFO(result.printed);
    CHECK(result.printed.find("s:/* @struct<noforward> @print */ type = \n") != std::string::npos);
    CHECK(result.printed.find("b:/* @print @value */ <T: type, > type = \n") != std::string::npos);
}

TEST_CASE("@print splits an interpolation's format where lowering does",
          "[reflection][print][hunt]") {
    const auto result = cppfrontier::translator{}.translate_source(
        "call: (f) -> int = f();\n"
        "t: @print type = {\n"
        "    s: (this, x: int) -> std::string =\n"
        "        \"(call(:() = 5;))$ (:() = x$;())$ (x:>5)$ (1 + :() = 2;():<3)$\";\n"
        "    q: (x: int) -> std::string = \"(x:\\\"^4)$ (x:\\\\>3)$ (x < 2:>6)$\";\n"
        "}\n");
    REQUIRE_FALSE(result.has_errors());
    INFO(result.printed);
    CHECK(result.printed.find("\"\" + cpp2::to_string(call(:() = 5;)) + \" \" + "
                              "cpp2::to_string(:() = x$;()) + \" \" + "
                              "cpp2::to_string(x, \"{:>5}\") + \" \" + "
                              "cpp2::to_string(1 + :() = 2;(), \"{:<3}\") + \"\"") !=
          std::string::npos);
    CHECK(result.printed.find("cpp2::to_string(x, \"{:\\\"^4}\") + \" \" + "
                              "cpp2::to_string(x, \"{:\\\\>3}\") + \" \" + "
                              "cpp2::to_string(x < 2, \"{:>6}\")") != std::string::npos);
}

TEST_CASE("@print expands interpolations as lowering reads them", "[reflection][print][hunt]") {
    const auto result = cppfrontier::translator{}.translate_source(
        "t: @print type = {\n"
        "    x: int = 1;\n"
        "    f: (this) -> std::string = \"a (x:>3)$ ('\\\\')$ (std::string(\\\"s\\\"))$(x)$\";\n"
        "    g: (this) -> std::string = $R\"d(r (x)$ \"(x:x)$\")d\";\n"
        "}\n");
    REQUIRE_FALSE(result.has_errors());
    INFO(result.printed);
    CHECK(result.printed.find(
              "= \"a \" + cpp2::to_string(x, \"{:>3}\") + \" \" + cpp2::to_string('\\\\') + "
              "\" \" + cpp2::to_string(std::string(\"s\")) + cpp2::to_string(x) + \"\";\n") !=
          std::string::npos);
    CHECK(result.printed.find(
              "= R\"d(r )d\" + cpp2::to_string(x) + R\"d( \")d\" + cpp2::to_string(x, \"{:x}\") + "
              "R\"d(\")d\";\n") != std::string::npos);
}

TEST_CASE("@copyable generates the copy and move functions", "[reflection][copyable]") {
    const auto result = cppfrontier::translator{}.translate_source(
        "C: @copyable type = {\n"
        "    public n: int = 1;\n"
        "    operator=: (out this, v: int) = { n = v; }\n"
        "}\n"
        "main: () = { a: C = 5; b := a; c: C = (move b); d: C = 0; d = c; }\n");
    INFO(result.cpp1);
    REQUIRE_FALSE(result.has_errors());
    CHECK(result.cpp1.find("C([[maybe_unused]] C const& that) = default;") != std::string::npos);
    CHECK(result.cpp1.find("auto operator=([[maybe_unused]] C&& that) noexcept -> C& = default;") !=
          std::string::npos);
    CHECK(compile_check(result.cpp1));

    const auto partial = cppfrontier::translator{}.translate_source(
        "P: @copyable type = { n: int = 1; operator=: (out this, move that) = { } }\n");
    CHECK(partial.has_errors());
}

TEST_CASE("A metafunction reserves the names it generates",
          "[reflection][review]") {
    const auto diagnosed = [](const std::string& source) {
        const auto result = cppfrontier::translator{}.translate_source(source);
        auto messages = std::vector<std::string>{};
        for (const auto& diagnostic : result.diagnostics) {
            if (diagnostic.code == "metafunction-reserved-name") {
                messages.push_back(diagnostic.message);
            }
        }
        return messages;
    };
    for (const auto& [source, reserved] : std::to_array<std::pair<const char*, const char*>>({
             {"E: @enum type = { a; to_string; }\n", "in a '@enum' type, the name 'to_string'"},
             {"H: @hashable type = { x: int = 1; hash: int = 2; }\n",
              "in a '@hashable' type, the name 'hash'"},
             {"H: @hashable type = { x: int = 1; hash: type == int; }\n",
              "in a '@hashable' type, the name 'hash'"},
             {"V: @adt type = { A: (x: int); is_A: (y: int); }\n",
              "in a '@adt' type, the name 'is_A'"},
             {"V: @adt type = { A: (x: int); as_A: (y: int); }\n",
              "in a '@adt' type, the name 'as_A'"},
             {"V: @adt type = { A: (x: int); cpp2_adt_value: (y: int); }\n",
              "in a '@adt' type, the name 'cpp2_adt_value'"},
             {"E: @enum type = { a; _value; }\n", "in a '@enum' type, the name '_value'"},
             {"_value: @enum type = { a; }\n", "in a '@enum' type, the name '_value'"},
             {"U: @union type = { i: int; _storage: int == 1; }\n",
              "in a '@union' type, the name '_storage'"},
             {"U: @union type = { i: int; _discriminator: (this) = { } }\n",
              "in a '@union' type, the name '_discriminator'"},
             // A generated function other than a constructor clashes with the type.
             {"set_a: @union type = { a: int; }\n", "in a '@union' type, the name 'set_a'"},
             {"_destroy: @union type = { a: int; }\n", "in a '@union' type, the name '_destroy'"},
             {"to_string: @enum type = { a; }\n", "in a '@enum' type, the name 'to_string'"},
             {"hash: @hashable type = { x: int = 1; }\n",
              "in a '@hashable' type, the name 'hash'"}})) {
        INFO(source);
        const auto messages = diagnosed(source);
        REQUIRE(messages.size() == 1);
        CHECK(messages.front().starts_with(reserved));
    }
    CHECK(diagnosed("H: @hashable type = { x: int = 1; _: int = 2; }\n").empty());
    CHECK(diagnosed("H: @hashable type = { x: int = 1; _y: int = 2; }\n").empty());
    CHECK(diagnosed("S: @struct type = { _x: int; }\n").empty());
    // Generated constructors have the type's name, and overload.
    CHECK(diagnosed("_v: @value type = { x: int = 0; }\n").empty());
    CHECK(diagnosed("_u: @union type = { i: int; }\n").empty());
    // The accessors of an alternative `_x` are generated functions, which overload.
    CHECK(diagnosed("U: @union type = { _x: int; }\n").empty());
    CHECK(diagnosed("U: @union type = { i: int; s: std::string; }\n").empty());
    CHECK(diagnosed("V: @value type = { x: int = 0; operator=: (out this, y: int) = { x = y; } }\n")
              .empty());
}

TEST_CASE("A written function may overload a function a metafunction generates",
          "[reflection]") {
    const auto result = cppfrontier::translator{}.translate_source(
        "E: @enum type = {\n"
        "    a; b;\n"
        "    to_string: (this, prefix: std::string) -> std::string = prefix + to_string();\n"
        "}\n"
        "F: @flag_enum type = { x; y; has: (this) -> bool = true; }\n"
        "H: @hashable type = { v: int = 1; hash: (this, k: int) -> int = k; }\n"
        "S: @singleton type = { n: int = 0; instance: (x: int) -> int = x; }\n"
        "U: @union type = { a: int; set_a: (inout this) = set_a(7); }\n"
        "main: () = {\n"
        "    e: E = E::b;\n"
        "    u: U = ();\n"
        "    u.set_a();\n"
        "    std::cout << e.to_string(\"E: \") << \" \" << F().has() << \" \" << H().hash(3)\n"
        "              << \" \" << S::instance(4) << \" \" << u.a() << \"\\n\";\n"
        "}\n");
    for (const auto& diagnostic : result.diagnostics) INFO(diagnostic.message);
    INFO(result.cpp1);
    REQUIRE_FALSE(result.has_errors());
    CHECK(compile_and_run(result.cpp1, "overload-generated") == "E: b 1 3 4 7\n");
}

TEST_CASE("A generated name is reserved at the member that reuses it", "[reflection][hunt]") {
    const auto reserved_at = [](const std::string& source) {
        const auto result = cppfrontier::translator{}.translate_source(source);
        const auto found = std::find_if(result.diagnostics.begin(), result.diagnostics.end(),
            [](const auto& issue) { return issue.code == "metafunction-reserved-name"; });
        return found == result.diagnostics.end() ? std::optional<std::uint32_t>{}
                                                 : std::optional{found->span.begin.column};
    };
    // @singleton always generates instance().
    CHECK(reserved_at("S: @singleton type = { instance: int = 0; }\n") == 24u);
    CHECK(reserved_at("S: @singleton type = { instance: type == int; }\n") == 24u);
    // A union alternative's accessors would clash with the functions and data
    // the union generates beside them.
    for (const auto* name : {"_destroy", "_take", "_storage", "_discriminator"}) {
        INFO(name);
        CHECK(reserved_at(std::string{"U: @union type = { a: int; "} + name + ": int; }\n") ==
              28u);
    }
    // Two written enumerators are a redeclaration, which Cpp1 reports.
    CHECK_FALSE(reserved_at("E: @enum type = { a; b := 1; a := 2; }\n"));
    CHECK_FALSE(reserved_at("E: @flag_enum type = { a; a; }\n"));
}

TEST_CASE("A member cannot have its type's name", "[reflection][hunt]") {
    const auto named_type_at = [](const std::string& source) {
        const auto result = cppfrontier::translator{}.translate_source(source);
        auto columns = std::vector<std::uint32_t>{};
        for (const auto& issue : result.diagnostics) {
            CHECK(issue.code == "member-named-type");
            columns.push_back(issue.span.begin.column);
        }
        return columns;
    };
    CHECK(named_type_at("V: @value type = { x: int = 0; V: (this) = { } }\n") ==
          std::vector<std::uint32_t>{32});
    CHECK(named_type_at("E: @enum type = { a; E; }\n") == std::vector<std::uint32_t>{22});
    CHECK(named_type_at("T: type = { T: int = 0; }\n") == std::vector<std::uint32_t>{13});
    CHECK(named_type_at("B: <X> type = { B: type = { } }\n") == std::vector<std::uint32_t>{17});
    CHECK(named_type_at("N: namespace = { N: int = 0; }\n").empty());
    const auto adt = cppfrontier::translator{}.translate_source("X: @adt type = { X: (x: int); }\n");
    REQUIRE(adt.diagnostics.size() == 1);
    CHECK(adt.diagnostics.front().code == "member-named-type");
}

TEST_CASE("A misplaced this-specifier is reported once at the specifier", "[reflection][hunt]") {
    const auto only = [](const std::string& source) {
        const auto result = cppfrontier::translator{}.translate_source(source);
        REQUIRE(result.diagnostics.size() == 1);
        return result.diagnostics.front();
    };
    const auto twice = only("B: @polymorphic_base type = { f: (virtual this) = { } }\n"
                            "D: type = { this: B = (); f: (final override this) = { } }\n");
    CHECK(twice.code == "invalid-this-specifier");
    CHECK(twice.span.begin.line == 2);
    CHECK(twice.span.begin.column == 37);
    CHECK(twice.message.find("one of virtual, override and final") != std::string::npos);
    const auto named = only("T: type = { f: (virtual x: int) = { } }\n");
    CHECK(named.code == "invalid-this-specifier");
    CHECK(named.span.begin.column == 17);
}

TEST_CASE("a repeated enumerator is reported at its second declaration", "[reflection][enum]") {
    for (const auto* metaclass : {"@enum", "@flag_enum"}) {
        INFO(metaclass);
        const auto result = cppfrontier::translator{}.translate_source(
            std::string{"E: "} + metaclass + " type = { a; b; a; }\nmain: () = { }\n");
        REQUIRE(result.diagnostics.size() == 1);
        CHECK(result.diagnostics.front().code == "enum-duplicate-enumerator");
        CHECK(result.diagnostics.front().message == "'a' is already an enumerator of E");
        CHECK(result.diagnostics.front().span.begin.column ==
              static_cast<std::uint32_t>(std::string_view{metaclass}.size() + 20));
    }
}

TEST_CASE("@flag_enum reports a reserved name at the enumerator", "[reflection][review]") {
    const auto result = cppfrontier::translator{}.translate_source(
        "F: @flag_enum type = {\n    a;\n    b;\n    none;\n}\n");
    REQUIRE(result.has_errors());
    const auto found = std::find_if(result.diagnostics.begin(), result.diagnostics.end(),
        [](const auto& issue) { return issue.message.find("'none' is reserved") != std::string::npos; });
    REQUIRE(found != result.diagnostics.end());
    CHECK(found->span.begin.line == 4);
    CHECK(found->span.begin.column == 5);
}

TEST_CASE("an enumerator of a repeated name and value is reported once",
          "[reflection][enum][hunt]") {
    for (const auto* source : {"F: @flag_enum type = { none := 0; a; }\n",
                               "E: @enum type = { a := 1; a := 1; }\n"}) {
        INFO(source);
        const auto result = cppfrontier::translator{}.translate_source(source);
        REQUIRE(result.diagnostics.size() == 1);
        CHECK(result.diagnostics.front().code != "enum-duplicate-value");
    }
}

TEST_CASE("@print shows the access and virtual that metafunctions give members",
          "[reflection][review]") {
    const auto result = cppfrontier::translator{}.translate_source(
        "shape: @interface @print type = {\n"
        "    draw: (this);\n"
        "    move: (inout this, dx: int);\n"
        "    public size: (virtual this) -> int;\n"
        "}\n");
    INFO(result.printed);
    REQUIRE_FALSE(result.has_errors());
    CHECK(result.printed.find("    public draw:(virtual in this, );\n") != std::string::npos);
    CHECK(result.printed.find("        virtual inout this, \n") != std::string::npos);
    CHECK(result.printed.find("    public size:(virtual in this, )") != std::string::npos);
}

TEST_CASE("@print shows the public access @polymorphic_base gives functions",
          "[reflection][hunt]") {
    const auto result = cppfrontier::translator{}.translate_source(
        "base: @polymorphic_base @print type = {\n"
        "    g: (virtual this) -> int = 1;\n"
        "    private h: (this) = { }\n"
        "    x: int = 0;\n"
        "}\n");
    INFO(result.printed);
    REQUIRE_FALSE(result.has_errors());
    CHECK(result.printed.find("    public g:(virtual in this, ) -> move int = 1;\n") !=
          std::string::npos);
    CHECK(result.printed.find("    private h:(in this, )") != std::string::npos);
    CHECK(result.printed.find("    x: int = 0;\n") != std::string::npos);
}

TEST_CASE("@print shows the access and virtual of the special members metafunctions generate",
          "[reflection][print][hunt]") {
    const auto result = cppfrontier::translator{}.translate_source(
        "shape: @interface @print type = { draw: (this); }\n"
        "base: @polymorphic_base @print type = { x: int = 0; }\n");
    INFO(result.printed);
    REQUIRE_FALSE(result.has_errors());
    CHECK(result.printed.find("    protected operator=:(\n        out this, \n        in that, \n") !=
          std::string::npos);
    CHECK(result.printed.find("    operator=:(virtual move this, ) = \n") != std::string::npos);
    CHECK(result.printed.find("    operator=:(move this, )") == std::string::npos);
}

TEST_CASE("a constructor checks its preconditions before its member initializers",
          "[reflection][contracts]") {
    const auto result = cppfrontier::translator{}.translate_source(
        "X: type = {\n"
        "    name: std::string = ();\n"
        "    v: std::vector<int> = ();\n"
        "    operator=: (out this, move n: std::string) pre(!n.empty()) = { name = n; v = (1, 2); }\n"
        "    operator=: (out this, a: int, out r: int) pre(a > 0) = { name = (); r = a; v = (a, 2); }\n"
        "    operator=: (out this, a: int) pre(a > 1) = { }\n"
        "}\n");
    INFO(result.cpp1);
    REQUIRE_FALSE(result.has_errors());
    CHECK(result.cpp1.find("name{([& CPP2_SOURCE_LOCATION_CAPTURE]{ "
                           "if (cpp2::cpp2_default.is_active() && "
                           "!(!CPP2_UFCS(empty)(n)()) ) { cpp2::impl::report_violation_at("
                           "cpp2::cpp2_default, \"\" CPP2_SOURCE_LOCATION_CAPTURED); } }(), "
                           "CPP2_FORWARD(n))}, v{1, 2}") !=
          std::string::npos);
    CHECK(result.cpp1.find("name{}, v{([& CPP2_SOURCE_LOCATION_CAPTURE]{ "
                           "if (cpp2::cpp2_default.is_active() && "
                           "!(cpp2::impl::cmp_greater_literal(a,cpp2::impl::zero)) ) { cpp2::impl::report_violation_at("
                           "cpp2::cpp2_default, \"\" CPP2_SOURCE_LOCATION_CAPTURED); } }(), r.construct(std::type_identity_t<int>{a}), a), 2}") !=
          std::string::npos);
    // With no member initializer, the body checks them first.
    const auto bare = result.cpp1.find("X::X(cpp2::impl::in<int> a)  {\n");
    REQUIRE(bare != std::string::npos);
    CHECK(result.cpp1.find("cmp_greater_literal(a,1)", bare) < result.cpp1.find("\n}", bare));
    // The generated assignments check them before they assign the members.
    for (const auto* signature : {"auto X::operator=(std::string&& n) -> X&",
                                  "auto X::operator=(cpp2::impl::in<int> a) -> X&"}) {
        INFO(signature);
        const auto assignment = result.cpp1.find(signature);
        REQUIRE(assignment != std::string::npos);
        CHECK(result.cpp1.find("report_violation", assignment) <
              result.cpp1.find("name = ", assignment));
    }
    CHECK(compile_check(result.cpp1));
}

TEST_CASE("a constructor's precondition group and flags read no member before it is initialized",
          "[reflection][contracts][hunt]") {
    const auto result = cppfrontier::translator{}.translate_source(
        "X: type = {\n"
        "    grp: cpp2::contract_group = ();\n"
        "    on: bool = true;\n"
        "    operator=: (out this, x: int) pre<grp>(x > 0) = { }\n"
        "    operator=: (out this, x: int, y: int) pre<cpp2::testing, on>(x > y) = { }\n"
        "    operator=: (out this, x: std::string) pre<unevaluated>(on) = { }\n"
        "}\n");
    auto spans = std::vector<std::pair<std::uint32_t, std::uint32_t>>{};
    for (const auto& diagnostic : result.diagnostics) {
        if (diagnostic.code == "use-before-initialization") {
            spans.emplace_back(diagnostic.span.begin.line, diagnostic.span.begin.column);
        }
    }
    CHECK(spans == std::vector<std::pair<std::uint32_t, std::uint32_t>>{{4, 39}, {5, 62}});
    // A group of the program, or a member after its initialization, is read.
    const auto valid = cppfrontier::translator{}.translate_source(
        "grp: cpp2::contract_group = ();\n"
        "X: type = {\n"
        "    on: bool = true;\n"
        "    operator=: (out this, x: int) pre<grp>(x > 0) post<grp, on>(x > 1) = { }\n"
        "}\n");
    INFO(valid.cpp1);
    CHECK_FALSE(valid.has_errors());
}

TEST_CASE("a base is a class type", "[reflection][bases][diagnostics][hunt]") {
    for (const auto* base : {"const b", "*b", "* const b", "i32", "int", "*(x: int) -> int"}) {
        const auto source = std::string{"b: type = { }\nd: type = { this: "} + base + "; }\n";
        INFO(source);
        const auto result = cppfrontier::translator{}.translate_source(source);
        CHECK(std::any_of(result.diagnostics.begin(), result.diagnostics.end(),
                          [](const auto& value) { return value.code == "non-class-base"; }));
    }
    const auto valid = cppfrontier::translator{}.translate_source(
        "b: type = { }\nd: type = { this: b; this: std::vector<int>; }\n");
    CHECK_FALSE(valid.has_errors());
}

TEST_CASE("a using-declaration hides no base or alias from the metafunctions", "[reflection]") {
    const auto codes = [](const std::string& source) {
        auto found = std::vector<std::string>{};
        for (const auto& issue : cppfrontier::translator{}.translate_source(source).diagnostics) found.push_back(issue.code);
        return found;
    };
    const auto unassignable = std::vector<std::string>{"generated-assignment-member"};
    // One that inherits the constructors of `B` declares no `B`.
    for (const auto* use : {"", "using B::B;", "using B::operator=;"}) {
        INFO(use);
        CHECK(codes(std::string{"B: type = { operator=: (out this) = { } operator=: (out this, move that) = { } }\n"
                                "E: @copyable type = { this: B = (); "} + use + " }\n") == unassignable);
    }
    // One of an alias names what the alias does.
    for (const auto* use : {"Ref: type == detail::Ref;", "using detail::Ref;", "using detail::_;"}) {
        INFO(use);
        CHECK(codes(std::string{"lib: namespace = {\n    detail: namespace = { Ref: type == cpp1_ref<int>; }\n    "} + use +
                    "\n    H: @copyable type = { r: Ref; operator=: (out this, x: Ref) = { r = x; } }\n}\n") == unassignable);
    }
}
