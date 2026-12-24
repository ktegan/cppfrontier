#include <catch2/catch_all.hpp>
#include <cppfrontier/translator.hpp>

#include "../../src/check/runner.hpp"
#include "../../src/unit_check.hpp"
#include "../../src/scope_model.hpp"
#include "../support/fake_facts.hpp"

#include <string>
#include <vector>

namespace {

using cppfrontier::node_kind;

// A program that the typed checks read with the facts a test gives.
struct with_facts final {
    cppfrontier::translation_result result;
    cppfrontier::test::fake_facts known;

    explicit with_facts(const std::string& source) {
        result = cppfrontier::translator{}.translate_source(source);
        REQUIRE_FALSE(result.has_errors());
    }

    [[nodiscard]] auto node(std::uint32_t line, std::uint32_t column, node_kind kind) const -> cppfrontier::cpp2_ref {
        for (const auto& range : result.lowered.main.map) {
            const auto& value = range.node;
            if (value.kind == kind && value.span.begin.line == line && value.span.begin.column == column) {
                return value;
            }
        }
        FAIL("no node at " << line << ":" << column);
        return {};
    }

    // The value at `line`:`column` has `type` in `context`.
    auto value(std::uint32_t line, std::uint32_t column, cppfrontier::type_ref type,
               cppfrontier::context_id context, node_kind kind = node_kind::name) -> void {
        const auto at = node(line, column, kind);
        known.types_of[{at, context}] = type;
        known.categories[{at, context}] = cppfrontier::value_category::lvalue;
    }

    [[nodiscard]] auto check() const -> std::vector<cppfrontier::diagnostic> {
        const auto scopes = cppfrontier::scope_model{result.program};
        auto found = std::vector<cppfrontier::diagnostic>{};
        cppfrontier::run_checks(cppfrontier::check_phase::typed,
                                {result.program, scopes, result.tokens, result.options, &known}, found);
        return found;
    }
};

auto integer(cppfrontier::test::fake_facts& known, std::string name, bool is_signed, std::uint32_t bits)
    -> cppfrontier::type_ref {
    auto value = cppfrontier::type_info{.cpp2 = name, .cpp1 = name, .scalar = true, .integral = true,
                                        .is_signed = is_signed};
    value.bits = bits;
    return known.add_type(value);
}

}

TEST_CASE("a mixed-sign comparison is reported in each instantiation that has one",
          "[facts][operand-types]") {
    auto program = with_facts{"f: (a, b) -> bool = a == b;\n"};
    const auto entity = program.node(1, 1, node_kind::declaration);
    const auto mixed = program.known.add_instantiation(entity, "f<u32, int>");
    const auto same = program.known.add_instantiation(entity, "f<int, int>");
    const auto u32 = integer(program.known, "u32", false, 32);
    const auto i32 = integer(program.known, "int", true, 32);
    program.value(1, 21, u32, mixed);
    program.value(1, 26, i32, mixed);
    program.value(1, 21, i32, same);
    program.value(1, 26, i32, same);
    const auto found = program.check();
    REQUIRE(found.size() == 1);
    CHECK(found[0].code == "mixed-sign-comparison");
    CHECK(found[0].span.begin.column == 21);
    CHECK(found[0].message.ends_with("(in `f<u32, int>`)"));
}

TEST_CASE("an unsigned type narrower than int compares with either signedness",
          "[facts][operand-types]") {
    auto program = with_facts{"f: (a, b) -> bool = a < b;\n"};
    const auto entity = program.node(1, 1, node_kind::declaration);
    const auto narrow = program.known.add_instantiation(entity, "f<u16, int>");
    program.value(1, 21, integer(program.known, "u16", false, 16), narrow);
    program.value(1, 25, integer(program.known, "int", true, 32), narrow);
    CHECK(program.check().empty());
}

TEST_CASE("pointer arithmetic is reported where an operand's type is a pointer",
          "[facts][operand-types]") {
    auto program = with_facts{"f: (p, n) = { _ = p + n; _ = n + n; }\n"};
    const auto entity = program.node(1, 1, node_kind::declaration);
    const auto context = program.known.add_instantiation(entity, "f<int*, int>");
    auto pointer = cppfrontier::type_info{.cpp2 = "*int", .cpp1 = "int *", .scalar = true};
    pointer.pointer = true;
    const auto i32 = integer(program.known, "int", true, 32);
    program.value(1, 19, program.known.add_type(pointer), context);
    program.value(1, 23, i32, context);
    program.value(1, 30, i32, context);
    program.value(1, 34, i32, context);
    const auto found = program.check();
    REQUIRE(found.size() == 1);
    CHECK(found[0].code == "pointer-arithmetic");
    CHECK(found[0].span.begin.column == 21);
}

TEST_CASE("an assigned literal is checked against the target's type",
          "[facts][operand-types]") {
    auto program = with_facts{"f: (inout x) = { x = 300; }\n"};
    const auto entity = program.node(1, 1, node_kind::declaration);
    const auto context = program.known.add_instantiation(entity, "f<u8>");
    program.value(1, 18, integer(program.known, "u8", false, 8), context);
    const auto found = program.check();
    REQUIRE(found.size() == 1);
    CHECK(found[0].code == "narrowing-assignment");
    CHECK(found[0].message.starts_with("'300' does not fit in x, of type u8 (0 to 255)"));
}

namespace {

auto at(std::uint32_t line, std::uint32_t column) -> cppfrontier::source_span {
    return {{line, column}, {line, column}};
}

auto of_clang(std::string code, cppfrontier::source_span span, cppfrontier::clang_rule rule)
    -> cppfrontier::compiled_diagnostic {
    return {{.code = std::move(code), .severity = cppfrontier::diagnostic_severity::warning, .span = span}, rule};
}

}

TEST_CASE("Clang's diagnostics that restate a typed error at its place are dropped", "[operand-types]") {
    using cppfrontier::clang_rule;
    const auto typed = std::vector<cppfrontier::diagnostic>{
        {.code = "mixed-sign-comparison", .span = {{1, 5}, {1, 10}}},
        {.code = "narrowing-assignment", .span = {{2, 9}, {2, 13}}},
        {.code = "shift-count", .span = {{4, 9}, {4, 13}}}};
    const auto found = cppfrontier::with_typed(
        {of_clang("mixed-sign-comparison", at(1, 5), clang_rule::other),
         of_clang("compiler-warning", at(1, 6), clang_rule::narrowing),
         of_clang("narrowing-conversion", at(2, 10), clang_rule::narrowing),
         of_clang("compiler-warning", at(2, 10), clang_rule::narrowing),
         of_clang("compiler-warning", at(2, 11), clang_rule::other),
         of_clang("mixed-sign-comparison", at(3, 5), clang_rule::other),
         of_clang("undefined-behavior", at(4, 2), clang_rule::shift_count),
         of_clang("undefined-behavior", at(4, 3), clang_rule::division_by_zero)},
        typed, {});
    auto places = std::vector<cppfrontier::source_span>{};
    for (const auto& value : found) places.push_back(value.span);
    CHECK(places == std::vector{typed[0].span, at(1, 6), typed[1].span, at(2, 11), at(3, 5), at(4, 3), typed[2].span});
}

TEST_CASE("Clang's error at a `?`'s early return gives way to the typed return-type error",
          "[operand-types][try-operator]") {
    using cppfrontier::clang_rule;
    const auto found = cppfrontier::with_typed(
        {of_clang("return-conversion", at(6, 5), clang_rule::empty_return),
         of_clang("return-conversion", at(4, 5), clang_rule::empty_return),
         of_clang("return-conversion", at(6, 6), clang_rule::other)},
        {{.code = "try-operator-return-type", .span = at(6, 18)}}, {});
    REQUIRE(found.size() == 3);
    CHECK(found[0].span == at(4, 5));
    CHECK(found[1].span == at(6, 6));
}

TEST_CASE("Clang's -Wreturn-stack-address of a return a typed error reports gives way to it",
          "[operand-types][invalidated-view]") {
    using cppfrontier::clang_rule;
    const auto found = cppfrontier::with_typed(
        {of_clang("owned-address-return", at(3, 43), clang_rule::returned_address),
         of_clang("owned-address-return", at(5, 12), clang_rule::returned_address)},
        {{.code = "escaping-borrow", .span = {{3, 1}, {3, 50}}},
         {.code = "escaping-borrow", .severity = cppfrontier::diagnostic_severity::warning, .span = {{5, 5}, {5, 14}}}},
        {});
    REQUIRE(found.size() == 3);
    CHECK(found[0].code == "escaping-borrow");
    CHECK(found[2].span == at(5, 12));
}
