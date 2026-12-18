#include <catch2/catch_all.hpp>
#include <cppfrontier/translator.hpp>

#include "../../src/ir_walk.hpp"
#include "../../src/mentions.hpp"
#include "../../src/scope_model.hpp"

namespace {

using cppfrontier::scope_model;

auto translate(const std::string& source) -> cppfrontier::translation_result {
    auto result = cppfrontier::translator{}.translate_source(source);
    REQUIRE_FALSE(result.has_errors());
    return result;
}

auto statements_of(const cppfrontier::ir_program& program, std::string_view name)
    -> const cppfrontier::statement_list& {
    for (const auto& declaration : program.declarations) {
        if (declaration.name == name) return declaration.function_statements->statements;
    }
    FAIL("no function " << name);
    static const auto empty = cppfrontier::statement_list{};
    return empty;
}

// The line of the declaration `name` names at `point`, or 0.
auto line_of(const scope_model& scopes, std::string_view name, cppfrontier::scope_point point)
    -> std::uint32_t {
    const auto* found = scopes.lookup(name, point);
    return found == nullptr ? 0 : found->span.begin.line;
}

}

TEST_CASE("a local is visible from its own declaration onward", "[scope-model]") {
    const auto result = translate(
        "x: int = 1;\n"
        "f: () = {\n"
        "    a := x;\n"
        "    x := 2;\n"
        "    b := x;\n"
        "}\n");
    const auto scopes = scope_model{result.program};
    const auto& body = statements_of(result.program, "f");
    CHECK(line_of(scopes, "x", scopes.at(*body[0])) == 1);
    CHECK(line_of(scopes, "x", scopes.at(*body[1])) == 4);
    CHECK(line_of(scopes, "x", scopes.at(*body[2])) == 4);
    const auto* local = scopes.lookup("x", scopes.at(*body[1]));
    REQUIRE(local != nullptr);
    CHECK(scopes.under_initialization(*local, scopes.at(*body[1])));
    CHECK_FALSE(scopes.under_initialization(*local, scopes.at(*body[2])));
    CHECK(scopes.declared_by(*body[1]) == local);
}

TEST_CASE("lookup finds parameters, members through this, and enclosing namespaces",
          "[scope-model]") {
    const auto result = translate(
        "N: namespace = {\n"
        "    limit: int = 3;\n"
        "    widget: type = {\n"
        "        size: int = 0;\n"
        "        grow: (inout this, by: int) = { size += by + limit; }\n"
        "    }\n"
        "}\n"
        "N: namespace = { more: int = 4; }\n"
        "g: () -> int = N::more + N::limit;\n");
    const auto scopes = scope_model{result.program};
    const auto* widget = scopes.lookup("N::widget", scopes.at(cppfrontier::source_position{9, 1}));
    REQUIRE(widget != nullptr);
    const auto* grow = scopes.member(*widget, "grow");
    REQUIRE(grow != nullptr);
    const auto inside = scopes.inside(grow->symbol);
    CHECK(line_of(scopes, "by", inside) == 5);
    CHECK(line_of(scopes, "size", inside) == 4);
    CHECK(line_of(scopes, "limit", inside) == 2);
    CHECK(scopes.enclosing_type(inside) == widget);
    // A reopened namespace shares its scope.
    CHECK(line_of(scopes, "N::more", scopes.at(cppfrontier::source_position{9, 1})) == 8);
    CHECK(line_of(scopes, "N::limit", scopes.at(cppfrontier::source_position{9, 1})) == 2);
    CHECK(scopes.parameter_of(grow->symbol, "by") != nullptr);
}

TEST_CASE("using declarations and directives name declarations in other scopes",
          "[scope-model]") {
    const auto result = translate(
        "A: namespace = { f: () = { } }\n"
        "B: namespace = { g: () = { } }\n"
        "h: () = {\n"
        "    using A::f;\n"
        "    using B::_;\n"
        "    f();\n"
        "    g();\n"
        "}\n");
    const auto scopes = scope_model{result.program};
    const auto& body = statements_of(result.program, "h");
    const auto* f = scopes.lookup("f", scopes.at(*body[2]));
    REQUIRE(f != nullptr);
    CHECK(f->kind == scope_model::entry_kind::using_name);
    CHECK(scopes.resolve(*f)->span.begin.line == 1);
    CHECK(line_of(scopes, "g", scopes.at(*body[3])) == 2);
    CHECK(line_of(scopes, "g", scopes.at(*body[0])) == 0);
}

TEST_CASE("statement parameters and function expressions nest where they appear",
          "[scope-model]") {
    const auto result = translate(
        "f: () = {\n"
        "    n := 1;\n"
        "    (copy i := n) while i < 3 next i++ { }\n"
        "    g := :(n: int) = n + 1;\n"
        "    _ = g(n);\n"
        "}\n");
    const auto scopes = scope_model{result.program};
    const auto& body = statements_of(result.program, "f");
    const auto& parameter = body[1]->as<cppfrontier::statement::block_form>().parameters.front();
    const auto* i = scopes.lookup("i", scopes.at(parameter));
    REQUIRE(i != nullptr);
    CHECK(i->kind == scope_model::entry_kind::statement_parameter);
    CHECK(scopes.under_initialization(*i, scopes.at(parameter)));
    CHECK(line_of(scopes, "i", scopes.at(*body[2])) == 0);

    const auto& expressions = result.program.function_expressions;
    REQUIRE(expressions.size() == 1);
    auto lambda = cppfrontier::invalid_symbol;
    for (const auto& declaration : result.program.declarations) {
        if (declaration.name == expressions.front().name) lambda = declaration.symbol;
    }
    // The parameter hides the local; the expression appears in `g`'s initializer.
    CHECK(line_of(scopes, "n", scopes.inside(lambda)) == 4);
    const auto* g = scopes.lookup("g", scopes.inside(lambda));
    REQUIRE(g != nullptr);
    CHECK(scopes.under_initialization(*g, scopes.inside(lambda)));
    CHECK(scopes.outside(lambda).scope == scopes.at(*body[2]).scope);
    // Positions inside the expression resolve to its parameter.
    CHECK(line_of(scopes, "n", scopes.at(cppfrontier::source_position{4, 22})) == 4);
    CHECK(line_of(scopes, "n", scopes.at(cppfrontier::source_position{5, 11})) == 2);
}

TEST_CASE("lookup_cpp1 finds the namespace-scope declarations of Cpp1 lines", "[scope-model]") {
    const auto result = translate(
        "struct legacy { int v; };\n"
        "namespace N { constexpr int limit = 3; int scale(int); int scale(double); }\n"
        "N: namespace = {\n"
        "    f: () -> int = limit;\n"
        "}\n"
        "g: () -> int = 0;\n");
    const auto scopes = scope_model{result.program};
    using kind = scope_model::entry_kind;
    const auto inner = scopes.inside(scopes.lookup("N::f", {0, 0})->symbol);
    const auto outer = scopes.inside(scopes.lookup("g", {0, 0})->symbol);
    const auto limit = scopes.lookup_cpp1("limit", inner);
    REQUIRE(limit.size() == 1);
    CHECK(limit[0]->kind == kind::object);
    CHECK(limit[0]->span.begin.line == 2);
    REQUIRE(limit[0]->cpp1 != nullptr);
    CHECK(limit[0]->cpp1->space == "N");
    CHECK(scopes.lookup("limit", inner) == nullptr);
    CHECK(scopes.lookup_cpp1("limit", outer).empty());
    CHECK(scopes.lookup_cpp1("N::scale", outer).size() == 2);
    CHECK(scopes.lookup_cpp1("::legacy", inner).size() == 1);
    CHECK(scopes.lookup_cpp1("legacy", inner).front()->kind == kind::type);
    CHECK(scopes.lookup_cpp1("missing", inner).empty());
}

TEST_CASE("a position finds the innermost of overlapping scopes", "[scope-model][hunt]") {
    // A given's functions move out to its namespace, inside the given's span.
    auto options = cppfrontier::translation_options{};
    REQUIRE(options.experiments.enable("given"));
    const auto result = cppfrontier::translator{}.translate_source(
        "Show: @trait type = { show: (this) -> int; }\n"
        "Show_int: @given<Show, int> type = {\n"
        "    show: (x: int) -> int = x + 1;\n"
        "}\n", options);
    REQUIRE_FALSE(result.has_errors());
    const auto scopes = scope_model{result.program};
    CHECK(line_of(scopes, "x", scopes.at(cppfrontier::source_position{3, 29})) == 3);
}

TEST_CASE("the names an inspect alternative or a for-comprehension binds are in scope in the rest of it",
          "[scope-model][hunt]") {
    auto options = cppfrontier::translation_options{};
    REQUIRE(options.experiments.enable("patterns"));
    REQUIRE(options.experiments.enable("comprehension"));
    const auto result = cppfrontier::translator{}.translate_source(
        "n: int = 5;\n"
        "f: (v: std::variant<int, double>) -> int = {\n"
        "    w: std::vector<int> = (1, 2);\n"
        "    _ = (for w do (n) yield n + 1);\n"
        "    return inspect v -> int { is int as n = :() -> int = n$ + 1;(); is _ = n; };\n"
        "}\n", options);
    REQUIRE_FALSE(result.has_errors());
    const auto scopes = scope_model{result.program};
    const auto at = [&](std::uint32_t line, std::uint32_t column) {
        const auto* found = scopes.lookup("n", scopes.at(cppfrontier::source_position{line, column}));
        return found == nullptr ? std::pair{0u, 0u}
                                : std::pair{found->span.begin.line, found->span.begin.column};
    };
    CHECK(at(4, 20) == std::pair{4u, 20u});  // the comprehension's name declares it
    CHECK(at(4, 29) == std::pair{4u, 20u});  // its value names it
    CHECK(at(4, 16) == std::pair{1u, 1u});   // its range does not
    CHECK(at(5, 41) == std::pair{5u, 41u});  // the alternative's name declares it
    CHECK(at(5, 58) == std::pair{5u, 41u});  // a capture in its value names it
    CHECK(at(5, 76) == std::pair{1u, 1u});   // the next alternative does not
    const auto* bound = scopes.lookup("n", scopes.at(cppfrontier::source_position{5, 58}));
    REQUIRE(bound != nullptr);
    CHECK(bound->is_expression_binding);
    CHECK_FALSE(scopes.under_initialization(*bound, scopes.at(cppfrontier::source_position{5, 58})));
    // A function expression in the value is nested in the alternative's scope.
    auto lambda = cppfrontier::invalid_symbol;
    for (const auto& declaration : result.program.declarations) {
        if (declaration.name == result.program.function_expressions.front().name) {
            lambda = declaration.symbol;
        }
    }
    CHECK(scopes.lookup("n", scopes.outside(lambda)) == bound);
    CHECK(scopes.outside_function_expression(*bound, scopes.inside(lambda)));
    // `is int as n` binds `v as int`; the comprehension's name is deduced.
    CHECK(bound->type.text == "int");
    const auto* named = scopes.lookup("n", scopes.at(cppfrontier::source_position{4, 29}));
    REQUIRE(named != nullptr);
    CHECK(named->type.is_wildcard());
}

TEST_CASE("a binding is T as n of a pattern test has type T, and of a value pattern is deduced",
          "[scope-model][hunt]") {
    auto options = cppfrontier::translation_options{};
    REQUIRE(options.experiments.enable("patterns"));
    REQUIRE(options.experiments.enable("condition-bindings"));
    const auto result = cppfrontier::translator{}.translate_source(
        "f: (v: std::variant<int, double>) -> int = {\n"
        "    if v is int as n { return n; }\n"
        "    return inspect v -> int { is (1) as k = k; is _ = 0; };\n"
        "}\n", options);
    REQUIRE_FALSE(result.has_errors());
    const auto scopes = scope_model{result.program};
    const auto* tested = scopes.lookup("n", scopes.at(cppfrontier::source_position{2, 31}));
    REQUIRE(tested != nullptr);
    CHECK(tested->type.text == "int");
    const auto* value = scopes.lookup("k", scopes.at(cppfrontier::source_position{3, 45}));
    REQUIRE(value != nullptr);
    CHECK(value->is_expression_binding);
    CHECK(value->type.is_wildcard());
}

TEST_CASE("a name that a text binds is not a mention of it in the scope model",
          "[scope-model][hunt]") {
    auto options = cppfrontier::translation_options{};
    REQUIRE(options.experiments.enable("patterns"));
    REQUIRE(options.experiments.enable("comprehension"));
    REQUIRE(options.experiments.enable("condition-bindings"));
    const auto result = cppfrontier::translator{}.translate_source(
        "f: (v: std::variant<int, double>, w: std::vector<int>) -> int = {\n"
        "    n := 1;\n"
        "    if v is int as k && k > n { return k; }\n"
        "    _ = (for w do (e) yield e + n);\n"
        "    return inspect v -> int { is int as n = n + 1; is _ = n; };\n"
        "}\n", options);
    REQUIRE_FALSE(result.has_errors());
    const auto scopes = scope_model{result.program};
    auto mentioned = std::vector<std::string>{};
    cppfrontier::ir_detail::visit_source_texts(result.program,
        [&](const cppfrontier::expression_text& text) {
            cppfrontier::for_each_mention(text, scopes, [&](const cppfrontier::mention& value) {
                if (value.name() == "int" || value.name() == "_") return;
                mentioned.push_back(value.name() + "@" +
                                    std::to_string(value.text->position_of(value.token)->line));
            });
        });
    std::ranges::sort(mentioned);
    // The condition's `k > n` names `n`, not `k`; the body's `k`, another
    // text, is a mention; the alternative's `n` is not, the wildcard's is.
    CHECK(mentioned == std::vector<std::string>{"k@3", "n@3", "n@4", "n@5", "v@3", "v@5", "w@4"});
}
