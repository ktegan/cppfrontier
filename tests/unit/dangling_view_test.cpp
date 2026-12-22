#include <catch2/catch_all.hpp>
#include <cppfrontier/translator.hpp>

#include "../../src/check/runner.hpp"
#include "../../src/scope_model.hpp"
#include "../support/fake_facts.hpp"

#include <string>
#include <vector>

namespace {

using cppfrontier::node_kind;
using cppfrontier::value_category;

// A program that the typed checks read with the facts a test gives.
struct with_facts final {
    cppfrontier::translation_result result;
    cppfrontier::test::fake_facts known;
    cppfrontier::type_ref string{};
    cppfrontier::type_ref view{};
    cppfrontier::decl_ref first{};

    explicit with_facts(const std::string& source) {
        result = cppfrontier::translator{}.translate_source(source);
        REQUIRE_FALSE(result.has_errors());
        auto owner = cppfrontier::type_info{.cpp2 = "std::string", .cpp1 = "std::string"};
        owner.holds = true;
        string = known.add_type(owner, cppfrontier::ownership::owner);
        auto pointer = cppfrontier::type_info{.cpp2 = "std::string_view", .cpp1 = "std::string_view"};
        pointer.refers = true;
        view = known.add_type(pointer, cppfrontier::ownership::pointer);
        first = known.add_decl({.qualified_name = "first"});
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

    // The node of kind `kind` written from `column` to before `end` on `line`.
    [[nodiscard]] auto node(std::uint32_t line, std::uint32_t column, std::uint32_t end, node_kind kind) const
        -> cppfrontier::cpp2_ref {
        for (const auto& range : result.lowered.main.map) {
            const auto& value = range.node;
            if (value.kind == kind && value.span.begin.line == line && value.span.begin.column == column &&
                value.span.end.column == end) {
                return value;
            }
        }
        FAIL("no node at " << line << ":" << column << "-" << end);
        return {};
    }

    auto fact(std::uint32_t line, std::uint32_t column, node_kind kind, cppfrontier::type_ref type,
              value_category category, cppfrontier::context_id context) -> void {
        fact(node(line, column, kind), type, category, context);
    }
    auto fact(const cppfrontier::cpp2_ref& at, cppfrontier::type_ref type, value_category category,
              cppfrontier::context_id context) -> void {
        known.types_of[{at, context}] = type;
        known.categories[{at, context}] = category;
    }

    // `first(value)` at `line`:`column` returns a view; its parameter is
    // `[[clang::lifetimebound]]` when `bound`.
    auto call_first(std::uint32_t line, std::uint32_t column, bool bound, cppfrontier::context_id context) -> void {
        fact(line, column, node_kind::call, view, value_category::prvalue, context);
        known.callees[{node(line, column, node_kind::call), context}] = cppfrontier::callee_info{
            .function = first, .parameters = {cppfrontier::passing::in}, .parameter_types = {string},
            .lifetimebound = {bound}};
    }

    [[nodiscard]] auto check() const -> std::vector<cppfrontier::diagnostic> {
        const auto scopes = cppfrontier::scope_model{result.program};
        auto found = std::vector<cppfrontier::diagnostic>{};
        cppfrontier::run_checks(cppfrontier::check_phase::typed,
                                {result.program, scopes, result.tokens, result.options, &known}, found);
        return found;
    }
};

}

TEST_CASE("a view from a lifetimebound parameter's temporary argument dangles once stored",
          "[facts][dangling-view]") {
    auto program = with_facts{
        "mk: () -> std::string = \"a\";\n"
        "first: (s: std::string) -> std::string_view = \"x\";\n"
        "f: () = { w: std::string_view = first(mk()); _ = w; }\n"};
    const auto pattern = cppfrontier::pattern_context;
    program.fact(3, 11, node_kind::local, program.view, value_category::lvalue, pattern);
    program.call_first(3, 33, true, pattern);
    program.fact(3, 39, node_kind::call, program.string, value_category::prvalue, pattern);
    const auto found = program.check();
    REQUIRE(found.size() == 1);
    CHECK(found[0].code == "dangling-view");
    CHECK(found[0].span.begin.column == 39);
    CHECK(found[0].span.end.column == 43);
    CHECK(found[0].message.starts_with("this expression makes a temporary std::string, which this view"));
}

TEST_CASE("a parameter without lifetimebound does not make a view dangle", "[facts][dangling-view]") {
    auto program = with_facts{
        "mk: () -> std::string = \"a\";\n"
        "first: (s: std::string) -> std::string_view = \"x\";\n"
        "f: () = { w: std::string_view = first(mk()); _ = w; }\n"};
    const auto pattern = cppfrontier::pattern_context;
    program.fact(3, 11, node_kind::local, program.view, value_category::lvalue, pattern);
    program.call_first(3, 33, false, pattern);
    program.fact(3, 39, node_kind::call, program.string, value_category::prvalue, pattern);
    CHECK(program.check().empty());
}

TEST_CASE("a temporary is reported in each instantiation that makes one that a view refers into",
          "[facts][dangling-view]") {
    auto program = with_facts{
        "first: (s: std::string) -> std::string_view = \"x\";\n"
        "f: <T> () = { w: std::string_view = first(T()); _ = w; }\n"};
    const auto entity = program.node(2, 1, node_kind::declaration);
    auto plain = cppfrontier::type_info{.cpp2 = "int", .cpp1 = "int", .scalar = true};
    const auto number = program.known.add_type(plain, cppfrontier::ownership::value);
    const auto owning = program.known.add_instantiation(entity, "f<std::string>");
    const auto scalar = program.known.add_instantiation(entity, "f<int>");
    for (const auto context : {owning, scalar}) {
        program.fact(2, 15, node_kind::local, program.view, value_category::lvalue, context);
        program.call_first(2, 37, true, context);
    }
    program.fact(2, 43, node_kind::call, program.string, value_category::prvalue, owning);
    program.fact(2, 43, node_kind::call, number, value_category::prvalue, scalar);
    const auto found = program.check();
    REQUIRE(found.size() == 1);
    CHECK(found[0].span.begin.column == 43);
    CHECK(found[0].message.ends_with("(in `f<std::string>`)"));
}

namespace {

// The facts of `first: (v: std::vector<int>) -> forward const int = v[0];`
// on line 2 in `context`, whose `v[0]` borrows from `v` when `bound`, and of
// its call `first(...)` at `line`:`column` as a callee in that context.
struct forward_first final {
    with_facts& program;
    cppfrontier::type_ref vector{};
    cppfrontier::type_ref vector_ref{};
    cppfrontier::type_ref number{};
    cppfrontier::decl_ref function{};
    cppfrontier::decl_ref parameter{};
    cppfrontier::decl_ref subscript{};

    explicit forward_first(with_facts& value) : program{value} {
        auto owner = cppfrontier::type_info{.cpp2 = "std::vector<int>", .cpp1 = "std::vector<int>"};
        owner.holds = true;
        owner.owner = true;
        vector = program.known.add_type(owner, cppfrontier::ownership::owner);
        auto reference = owner;
        reference.reference = true;
        reference.refers = true;
        vector_ref = program.known.add_type(reference, cppfrontier::ownership::pointer);
        number = program.known.add_type({.cpp2 = "int", .cpp1 = "int", .scalar = true}, cppfrontier::ownership::value);
        function = program.known.add_decl({.qualified_name = "first", .cpp2 = program.node(2, 1, node_kind::declaration)});
        parameter = program.known.add_decl({.qualified_name = "v", .cpp2 = program.node(2, 9, node_kind::parameter)});
        subscript = program.known.add_decl({.qualified_name = "std::vector<int>::operator[]"});
    }

    auto body(cppfrontier::context_id context) -> void {
        const auto name = program.node(2, 53, node_kind::name);
        program.fact(name, vector, value_category::lvalue, context);
        program.known.declarations[{name, context}] = parameter;
        const auto element = program.node(2, 53, 57, node_kind::expression);
        program.fact(element, number, value_category::lvalue, context);
        // Its result refers into its object, as its body would say.
        program.known.callees[{element, context}] = cppfrontier::callee_info{
            .function = subscript, .parameters = {cppfrontier::passing::copy}, .parameter_types = {number},
            .object = cppfrontier::passing::in, .object_lifetimebound = true};
    }

    auto call(std::uint32_t line, std::uint32_t column, std::uint32_t end, cppfrontier::context_id callee_context,
              cppfrontier::context_id context) -> void {
        const auto at = program.node(line, column, end, node_kind::call);
        program.fact(at, number, value_category::lvalue, context);
        program.known.callees[{at, context}] = cppfrontier::callee_info{
            .function = function, .parameters = {cppfrontier::passing::in}, .parameter_types = {vector_ref},
            .cpp2_declaration = program.node(2, 1, node_kind::declaration), .context = callee_context};
    }
};

}

TEST_CASE("a Cpp2 callee's forward result refers into the temporary argument it returns a part of",
          "[facts][dangling-view]") {
    auto program = with_facts{
        "mkv: () -> std::vector<int> = ();\n"
        "first: (v: std::vector<int>) -> forward const int = v[0];\n"
        "f: () = { r: * const int = first(mkv())&; _ = r; }\n"};
    const auto pattern = cppfrontier::pattern_context;
    auto first = forward_first{program};
    first.body(pattern);
    auto pointer = cppfrontier::type_info{.cpp2 = "* const int", .cpp1 = "int const*", .pointer = true};
    pointer.refers = true;
    program.fact(3, 11, node_kind::local, program.known.add_type(pointer), value_category::lvalue, pattern);
    first.call(3, 28, 40, pattern, pattern);
    program.fact(3, 34, node_kind::call, first.vector, value_category::prvalue, pattern);
    const auto found = program.check();
    REQUIRE(found.size() == 1);
    CHECK(found[0].code == "dangling-view");
    CHECK(found[0].span.begin.column == 34);
    CHECK(found[0].message.starts_with("this expression makes a temporary std::vector<int>"));
}

TEST_CASE("a Cpp2 callee's forward result does not dangle from an lvalue argument", "[facts][dangling-view]") {
    auto program = with_facts{
        "mkv: () -> std::vector<int> = ();\n"
        "first: (v: std::vector<int>) -> forward const int = v[0];\n"
        "f: () = { v := mkv(); r: * const int = first(v)&; _ = r; }\n"};
    const auto pattern = cppfrontier::pattern_context;
    auto first = forward_first{program};
    first.body(pattern);
    auto pointer = cppfrontier::type_info{.cpp2 = "* const int", .cpp1 = "int const*", .pointer = true};
    pointer.refers = true;
    program.fact(3, 23, node_kind::local, program.known.add_type(pointer), value_category::lvalue, pattern);
    first.call(3, 40, 48, pattern, pattern);
    program.fact(3, 46, node_kind::name, first.vector, value_category::lvalue, pattern);
    CHECK(program.check().empty());
}

TEST_CASE("a Cpp2 template callee's result refers into its argument as each instantiation's body does",
          "[facts][dangling-view]") {
    auto program = with_facts{
        "mkv: () -> std::vector<int> = ();\n"
        "first: (v: std::vector<int>) -> forward const int = v[0];\n"
        "f: () = { r: * const int = first(mkv())&; s: * const int = first(mkv())&; _ = r; _ = s; }\n"};
    const auto pattern = cppfrontier::pattern_context;
    auto first = forward_first{program};
    const auto entity = program.node(2, 1, node_kind::declaration);
    const auto borrowing = program.known.add_instantiation(entity, "first<std::vector<int>>");
    const auto other = program.known.add_instantiation(entity, "first<other>");
    // Only `borrowing` knows its body's subscript.
    first.body(borrowing);
    program.fact(program.node(2, 53, node_kind::name), first.vector, value_category::lvalue, other);
    auto pointer = cppfrontier::type_info{.cpp2 = "* const int", .cpp1 = "int const*", .pointer = true};
    pointer.refers = true;
    const auto pointer_type = program.known.add_type(pointer);
    program.fact(3, 11, node_kind::local, pointer_type, value_category::lvalue, pattern);
    program.fact(3, 43, node_kind::local, pointer_type, value_category::lvalue, pattern);
    first.call(3, 28, 40, borrowing, pattern);
    first.call(3, 60, 72, other, pattern);
    program.fact(3, 34, node_kind::call, first.vector, value_category::prvalue, pattern);
    program.fact(3, 66, node_kind::call, first.vector, value_category::prvalue, pattern);
    const auto found = program.check();
    REQUIRE(found.size() == 1);
    CHECK(found[0].span.begin.column == 34);
}

namespace {

// `holder` on line 1 with the member function `data` at `column`, which
// returns a view of `s` or of its parameter `t`, and its call `mk().data(...)`
// on line 3, of a temporary `holder`.
struct holder_data final {
    with_facts& program;
    cppfrontier::type_ref holder{};
    cppfrontier::decl_ref type{};
    cppfrontier::decl_ref member{};
    cppfrontier::decl_ref function{};

    holder_data(with_facts& value, std::uint32_t column) : program{value} {
        auto info = cppfrontier::type_info{.cpp2 = "holder", .cpp1 = "holder"};
        info.holds = true;
        type = program.known.add_decl({.qualified_name = "holder", .cpp2 = program.node(1, 1, node_kind::declaration)});
        info.declaration = type;
        holder = program.known.add_type(info, cppfrontier::ownership::owner);
        member = program.known.add_decl({.qualified_name = "holder::s", .parent = type, .field = true});
        function = program.known.add_decl({.qualified_name = "holder::data",
                                           .cpp2 = program.node(1, column, node_kind::declaration), .parent = type});
    }

    auto call(std::uint32_t column, std::uint32_t end, std::uint32_t declaration,
              std::vector<cppfrontier::passing> parameters, std::vector<cppfrontier::type_ref> types) -> void {
        const auto pattern = cppfrontier::pattern_context;
        const auto at = program.node(3, column, end, node_kind::call);
        program.fact(at, program.view, value_category::prvalue, pattern);
        program.known.callees[{at, pattern}] = cppfrontier::callee_info{
            .function = function, .parameters = std::move(parameters), .parameter_types = std::move(types),
            .object = cppfrontier::passing::in, .member = true,
            .cpp2_declaration = program.node(1, declaration, node_kind::declaration)};
        program.fact(program.node(3, column, column + 4, node_kind::call), holder, value_category::prvalue, pattern);
    }
};

}

TEST_CASE("a Cpp2 member function's view result refers into its temporary object", "[facts][dangling-view]") {
    auto program = with_facts{
        "holder: type = { s: std::string = \"a\"; data: (this) -> std::string_view = s; }\n"
        "mk: () -> holder = ();\n"
        "f: () = { w: std::string_view = mk().data(); _ = w; }\n"};
    const auto pattern = cppfrontier::pattern_context;
    auto holder = holder_data{program, 40};
    const auto member = program.node(1, 75, node_kind::name);
    program.fact(member, program.string, value_category::lvalue, pattern);
    program.known.declarations[{member, pattern}] = holder.member;
    program.fact(3, 11, node_kind::local, program.view, value_category::lvalue, pattern);
    holder.call(33, 44, 40, {}, {});
    const auto found = program.check();
    REQUIRE(found.size() == 1);
    CHECK(found[0].span.begin.column == 33);
    CHECK(found[0].message.starts_with("this expression makes a temporary holder"));
}

TEST_CASE("a Cpp2 member function named as a standard accessor borrows only what its result refers into",
          "[facts][dangling-view]") {
    auto program = with_facts{
        "holder: type = { s: std::string = \"a\"; data: (this, t: std::string_view) -> std::string_view = t; }\n"
        "mk: () -> holder = ();\n"
        "f: () = { w: std::string_view = mk().data(\"x\"); _ = w; }\n"};
    const auto pattern = cppfrontier::pattern_context;
    auto holder = holder_data{program, 40};
    const auto name = program.node(1, 96, node_kind::name);
    program.fact(name, program.view, value_category::lvalue, pattern);
    program.known.declarations[{name, pattern}] =
        program.known.add_decl({.qualified_name = "t", .cpp2 = program.node(1, 53, node_kind::parameter)});
    program.fact(3, 11, node_kind::local, program.view, value_category::lvalue, pattern);
    holder.call(33, 47, 40, {cppfrontier::passing::in}, {program.view});
    CHECK(program.check().empty());
}
