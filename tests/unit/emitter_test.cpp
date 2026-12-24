#include <catch2/catch_test_macros.hpp>
#include <catch2/catch_approx.hpp>

#include <cppfrontier/ir.hpp>
#include <cppfrontier/pipeline.hpp>
#include <cppfrontier/translator.hpp>

#include <algorithm>

#include "emit_support.hpp"
#include "test_support.hpp"

namespace {
auto function_with_parameters(std::initializer_list<cppfrontier::parameter> parameters) {
    auto declaration = cppfrontier::ir_declaration{};
    declaration.kind = cppfrontier::declaration_kind::function;
    declaration.name = "update";
    declaration.type = cppfrontier::parse_type("bool");
    declaration.parameters = parameters;
    declaration.span = {{1, 1}, {1, 16}};
    return declaration;
}

auto program_with_function(std::initializer_list<cppfrontier::parameter> parameters) {
    auto program = cppfrontier::ir_program{};
    program.declarations.push_back(function_with_parameters(parameters));
    return program;
}
}

TEST_CASE("function parameters lower from typed records", "[emitter][parameters]") {
    const auto program = program_with_function({
        {cppfrontier::passing_style::inout, cppfrontier::parse_type("std::string"), "text"},
        {cppfrontier::passing_style::in, cppfrontier::parse_type("int"), "count"},
        {cppfrontier::passing_style::out, cppfrontier::parse_type("int"), "value"},
    });
    const auto source = cppfrontier::source_text::from_bytes("update: () -> bool = { return true; }\n");
    const auto tokens = cppfrontier::tokenize(source, 1, 2);
    const auto output = test_support::emit_cpp1(program, source, tokens, {});
    REQUIRE(output.cpp1.find("auto update(std::string& text, cpp2::impl::in<int> count, cpp2::impl::out<int> value) -> bool") !=
            std::string::npos);
}

TEST_CASE("typed in parameters use the Cpp2 support type", "[emitter][parameters]") {
    const auto program = program_with_function({
        {cppfrontier::passing_style::in, cppfrontier::parse_type("i32"), "count"},
    });
    const auto source = cppfrontier::source_text::from_bytes(
        "update: () -> bool = { return true; }\n");
    const auto tokens = cppfrontier::tokenize(source, 1, 2);
    const auto output = test_support::emit_cpp1(program, source, tokens, {});
    INFO(output.cpp1);
    CHECK(output.cpp1.find("auto update(cpp2::impl::in<int> count) -> bool") != std::string::npos);
}

TEST_CASE("dependent typed in parameters remain const references",
          "[emitter][parameters][templates]") {
    auto declaration = function_with_parameters({
        {cppfrontier::passing_style::in, cppfrontier::parse_type("T"), "value"},
    });
    declaration.template_parameters.push_back(
        cppfrontier::template_parameter{.name = "T"});
    auto program = cppfrontier::ir_program{};
    program.declarations.push_back(std::move(declaration));

    const auto source = cppfrontier::source_text::from_bytes(
        "update: <T> (value: T) -> bool = { return true; }\n");
    const auto tokens = cppfrontier::tokenize(source, 1, 2);
    const auto output = test_support::emit_cpp1(program, source, tokens, {});
    INFO(output.cpp1);
    CHECK(output.cpp1.find("auto update(T const& value) -> bool") != std::string::npos);
    CHECK(output.cpp1.find("cpp2::impl::in<T>") == std::string::npos);
}

TEST_CASE("unnamed parameters receive deterministic unused names", "[emitter][parameters]") {
    const auto program = program_with_function({
        {cppfrontier::passing_style::in, cppfrontier::parse_type("int"), "_"},
        {cppfrontier::passing_style::inout, cppfrontier::parse_type("int"), "_"},
    });
    const auto source = cppfrontier::source_text::from_bytes(
        "update: () -> bool = { return true; }\n");
    const auto tokens = cppfrontier::tokenize(source, 1, 2);
    const auto output = test_support::emit_cpp1(program, source, tokens, {});
    INFO(output.cpp1);
    CHECK(output.cpp1.find("[[maybe_unused]] cpp2::impl::in<int> unnamed_param_1") !=
          std::string::npos);
    CHECK(output.cpp1.find("[[maybe_unused]] int& unnamed_param_2") != std::string::npos);
}

TEST_CASE("template return types remain intact", "[emitter][returns]") {
    const auto program = program_with_function({});
    auto declaration = program.declarations.front();
    declaration.type = cppfrontier::parse_type("std::vector<int>");
    auto templated = cppfrontier::ir_program{};
    templated.declarations.push_back(std::move(declaration));
    const auto source = cppfrontier::source_text::from_bytes(
        "update: () -> std::vector<int> = { return {}; }\n");
    const auto tokens = cppfrontier::tokenize(source, 1, 2);
    const auto output = test_support::emit_cpp1(templated, source, tokens, {});
    INFO(output.cpp1);
    CHECK(output.cpp1.find("auto update() -> std::vector<int>") != std::string::npos);
}

TEST_CASE("parameter passing styles lower to distinct Cpp1 forms", "[emitter][parameters]") {
    const auto program = program_with_function({
        {cppfrontier::passing_style::copy, cppfrontier::parse_type("std::string"), "copy_text"},
        {cppfrontier::passing_style::move, cppfrontier::parse_type("std::string"), "moved_text"},
        {cppfrontier::passing_style::forward, cppfrontier::parse_type("std::string"), "forwarded_text"},
    });
    const auto source = cppfrontier::source_text::from_bytes(
        "update: () -> bool = { return true; }\n");
    const auto tokens = cppfrontier::tokenize(source, 1, 2);
    const auto output = test_support::emit_cpp1(program, source, tokens, {});
    INFO(output.cpp1);
    CHECK(output.cpp1.find(
        "auto update(std::string copy_text, std::string&& moved_text, auto&& forwarded_text) -> bool") !=
        std::string::npos);
}

TEST_CASE("receiver qualifiers follow the this passing style",
          "[emitter][parameters][this]") {
    const auto result = cppfrontier::translator{}.translate_source(
        "Widget: type = {\n"
        "    peek: (this) -> int = 1;\n"
        "    get: (inout this) -> int = 2;\n"
        "    consume: (move this) -> int = 3;\n"
        "    operator=: (inout this, that) = { }\n"
        "}\n");
    INFO(result.cpp1);
    REQUIRE_FALSE(result.has_errors());
    CHECK(result.cpp1.find("auto peek() const& -> int") != std::string::npos);
    CHECK(result.cpp1.find("auto get()& -> int") != std::string::npos);
    CHECK(result.cpp1.find("auto consume()&& -> int") != std::string::npos);
    CHECK(result.cpp1.find("auto operator=([[maybe_unused]] Widget const& that) -> Widget&") !=
          std::string::npos);
}

TEST_CASE("move this operator= lowers to a destructor",
          "[emitter][types][destructor]") {
    const auto result = cppfrontier::translator{}.translate_source(
        "Widget: type = {\n"
        "    value: int = 0;\n"
        "    operator=: (move this) = { }\n"
        "}\n");
    INFO(result.cpp1);
    REQUIRE_FALSE(result.has_errors());
    CHECK(result.cpp1.find("~Widget() noexcept") != std::string::npos);
    CHECK(result.cpp1.find("operator=()&&") == std::string::npos);
}

TEST_CASE("destructors reject additional parameters",
          "[emitter][types][destructor][diagnostics]") {
    const auto result = cppfrontier::translator{}.translate_source(
        "Widget: type = { operator=: (move this, other: int) = { } }\n");
    CHECK(result.has_errors());
    CHECK(std::any_of(result.diagnostics.begin(), result.diagnostics.end(),
        [](const auto& diagnostic) { return diagnostic.code == "invalid-destructor-parameters"; }));
}

TEST_CASE("member comparison operators return bool or an ordering",
          "[emitter][types][comparisons][diagnostics]") {
    const auto translate = [](const char* member) {
        return cppfrontier::translator{}.translate_source(
            std::string{"T: type = { x: int = 0; "} + member + " }\n");
    };
    const auto rejected = [](const auto& result, std::string_view message) {
        return std::any_of(result.diagnostics.begin(), result.diagnostics.end(),
            [&](const auto& diagnostic) {
                return diagnostic.code == "comparison-return-type" &&
                    diagnostic.message.find(message) != std::string::npos;
            });
    };
    CHECK(rejected(translate("operator<=>: (this, that) -> int = 0;"),
                   "operator<=> must return std::strong_ordering"));
    CHECK(rejected(translate("operator==: (this, that) -> int = 0;"),
                   "operator== must return bool"));
    CHECK(rejected(translate("operator==: (this, that) = { }"), "operator== must return bool"));
    CHECK_FALSE(translate("operator<=>: (this, that) -> std::weak_ordering;").has_errors());
    CHECK_FALSE(translate("operator==: (this, that) -> bool;").has_errors());
    CHECK_FALSE(translate("operator<=>: (this, that) -> _ = x <=> that.x;").has_errors());
    CHECK_FALSE(translate("operator<=>: (this, that) = x <=> that.x;").has_errors());
    CHECK_FALSE(translate("operator<=>: (this, that) -> ::std::partial_ordering;").has_errors());
    CHECK(rejected(translate("operator<: (this, that) -> _ = x < that.x;"),
                   "operator< must return bool"));
}

TEST_CASE("every comparison operator has its return type checked",
          "[emitter][comparisons][diagnostics]") {
    const auto result = cppfrontier::translator{}.translate_source(
        "P: @struct type = { x: int = 0; }\n"
        "operator==: (a: P, b: P) -> int = a.x - b.x;\n"
        "operator!=: (a: P, b: P) = { }\n"
        "operator<: (a: P, b: P) -> _ = a.x < b.x;\n"
        "operator<=: (a: P, b: P) -> forward bool = true;\n"
        "operator>: (a: P, b: P) -> bool = a.x > b.x;\n"
        "operator>=: (a: P, b: P) -> std::string = \"\";\n"
        "operator<=>: (a: P, b: P) -> int = a.x - b.x;\n"
        "N: namespace = { operator<=>: (a: P, b: P) -> std::strong_ordering = a.x <=> b.x; }\n");
    auto messages = std::vector<std::string>{};
    for (const auto& diagnostic : result.diagnostics) {
        if (diagnostic.code == "comparison-return-type") messages.push_back(diagnostic.message);
    }
    CHECK(messages == std::vector<std::string>{
        "operator== must return bool", "operator!= must return bool",
        "operator< must return bool", "operator<= must return bool",
        "operator>= must return bool",
        "operator<=> must return std::strong_ordering, std::weak_ordering, or "
        "std::partial_ordering"});
}

TEST_CASE("a comparison's return type is read through aliases declared here",
          "[emitter][comparisons][diagnostics][hunt]") {
    const auto messages = [](const char* body) {
        const auto result = cppfrontier::translator{}.translate_source(
            std::string{"ord: type == std::weak_ordering;\nstr: type == std::string;\n"
                        "S: namespace == std;\nMine: type = { }\n"
                        "T: type = { x: int = 0; "} + body + " }\n");
        auto found = std::vector<std::string>{};
        for (const auto& diagnostic : result.diagnostics) {
            if (diagnostic.code == "comparison-return-type") found.push_back(diagnostic.message);
        }
        return found;
    };
    CHECK(messages("operator<=>: (this, that) -> ord = x <=> that.x;").empty());
    CHECK(messages("operator<=>: (this, that) -> S::strong_ordering = x <=> that.x;").empty());
    // A name that Cpp2 code does not declare, other than one in std, is left to Cpp1.
    CHECK(messages("operator<=>: (this, that) -> cpp1_ord = x <=> that.x;").empty());
    CHECK(messages("operator==: (this, that) -> cpp1_bool = x == that.x;").empty());
    const auto ordering = std::vector<std::string>{
        "operator<=> must return std::strong_ordering, std::weak_ordering, or "
        "std::partial_ordering"};
    CHECK(messages("operator<=>: (this, that) -> str = x <=> that.x;") == ordering);
    CHECK(messages("operator<=>: (this, that) -> S::string = x <=> that.x;") == ordering);
    CHECK(messages("operator<=>: (this, that) -> Mine = x <=> that.x;") == ordering);
    CHECK(messages("operator==: (this, that) -> S::string = x == that.x;") ==
          std::vector<std::string>{"operator== must return bool"});
}

TEST_CASE("a missing base initializer names the base type",
          "[emitter][types][constructors][diagnostics]") {
    const auto result = cppfrontier::translator{}.translate_source(
        "B: type = { operator=: (out this, v: int) = { } }\n"
        "D: type = { this: B; operator=: (out this) = { } }\n");
    CHECK(std::any_of(result.diagnostics.begin(), result.diagnostics.end(),
        [](const auto& diagnostic) {
            return diagnostic.code == "member-not-initialized" &&
                diagnostic.message.find("expected 'B = ...'") != std::string::npos &&
                diagnostic.message.find("because base 'B'") != std::string::npos;
        }));
}

TEST_CASE("out this is restricted to operator= constructors",
          "[emitter][types][constructors][diagnostics]") {
    const auto result = cppfrontier::translator{}.translate_source(
        "Widget: type = { build: (out this) = { } }\n");
    CHECK(result.has_errors());
    CHECK(std::any_of(result.diagnostics.begin(), result.diagnostics.end(),
        [](const auto& diagnostic) { return diagnostic.code == "invalid-constructor-name"; }));
}

TEST_CASE("typed out parameters use the Cpp2 out wrapper",
          "[emitter][parameters][out]") {
    const auto result = cppfrontier::translator{}.translate_source(
        "fill: (out value: int) = { value = 1; }\n");
    INFO(result.cpp1);
    REQUIRE_FALSE(result.has_errors());
    CHECK(result.cpp1.find("cpp2::impl::out<int> value") != std::string::npos);
    CHECK(result.cpp1.find("value.construct(std::type_identity_t<int>{1})") !=
          std::string::npos);
}

TEST_CASE("untyped out parameters take the caller's out wrapper", "[emitter][parameters][out]") {
    for (const auto spelling : {"fill: (out value) = { value = 1; }\n",
                                "fill: (out value: _) = { value = 1; }\n"}) {
        const auto result = cppfrontier::translator{}.translate_source(spelling);
        INFO(result.cpp1);
        REQUIRE_FALSE(result.has_errors());
        CHECK(result.cpp1.find("template<typename __cpp2_type_value> auto "
                               "fill(cpp2::impl::out<__cpp2_type_value> value_) -> void") !=
              std::string::npos);
        CHECK(result.cpp1.find("auto value = cpp2::impl::out(value_);") != std::string::npos);
        CHECK(result.cpp1.find("value.construct(1);") != std::string::npos);
    }
}

TEST_CASE("only in, inout, out, and move are valid this passing styles",
          "[emitter][types][parameters][diagnostics]") {
    for (const auto style : {"in_ref", "forward", "copy"}) {
        const auto source = std::string{"Widget: type = { read: ("} + style +
            " this) -> int = 0; }\n";
        const auto result = cppfrontier::translator{}.translate_source(source);
        INFO(style);
        CHECK(result.has_errors());
        CHECK(std::any_of(result.diagnostics.begin(), result.diagnostics.end(),
            [](const auto& diagnostic) {
                return diagnostic.code == "invalid-this-passing-style";
            }));
    }
}

TEST_CASE("reference-forced kinds lower to const references", "[emitter][parameters]") {
    const auto program = program_with_function({
        {cppfrontier::passing_style::in_ref, cppfrontier::parse_type("std::string"), "text"},
    });
    const auto source = cppfrontier::source_text::from_bytes(
        "update: () -> bool = { return true; }\n");
    const auto tokens = cppfrontier::tokenize(source, 1, 2);
    const auto output = test_support::emit_cpp1(program, source, tokens, {});
    INFO(output.cpp1);
    CHECK(output.cpp1.find("auto update(std::string const& text) -> bool") != std::string::npos);
}

TEST_CASE("forward_ref deduced returns lower to auto references", "[emitter][returns]") {
    const auto program = program_with_function({});
    auto declaration = program.declarations.front();
    declaration.deduction = cppfrontier::return_deduction::by_forwarding_ref;
    auto forwarded = cppfrontier::ir_program{};
    forwarded.declarations.push_back(std::move(declaration));
    const auto source = cppfrontier::source_text::from_bytes(
        "update: () -> forward_ref _ = { return value; }\n");
    const auto tokens = cppfrontier::tokenize(source, 1, 2);
    const auto output = test_support::emit_cpp1(forwarded, source, tokens, {});
    INFO(output.cpp1);
    CHECK(output.cpp1.find("auto update() -> auto&&") != std::string::npos);
}

TEST_CASE("typed forwarding returns retain reference qualification", "[emitter][returns][parameters]") {
    auto declaration = function_with_parameters({});
    declaration.type = cppfrontier::parse_type("std::string");
    declaration.deduction = cppfrontier::return_deduction::by_forwarding_typed;
    auto program = cppfrontier::ir_program{};
    program.declarations.push_back(std::move(declaration));
    const auto source = cppfrontier::source_text::from_bytes(
        "update: () -> forward std::string = { return value; }\n");
    const auto tokens = cppfrontier::tokenize(source, 1, 2);
    const auto output = test_support::emit_cpp1(program, source, tokens, {});
    INFO(output.cpp1);
    CHECK(output.cpp1.find("auto update() -> std::string&") != std::string::npos);
}

TEST_CASE("typed forwarding parameters contribute conversion constraints",
          "[emitter][parameters][requires]") {
    auto declaration = function_with_parameters({
        {cppfrontier::passing_style::forward, cppfrontier::parse_type("std::string"), "text"},
    });
    declaration.requires_clause = cppfrontier::parsed_expression{"true", {}};
    auto program = cppfrontier::ir_program{};
    program.declarations.push_back(std::move(declaration));
    const auto source = cppfrontier::source_text::from_bytes(
        "update: (forward text: std::string) requires true = { }\n");
    const auto tokens = cppfrontier::tokenize(source, 1, 2);
    const auto output = test_support::emit_cpp1(program, source, tokens, {});
    INFO(output.cpp1);
    CHECK(output.cpp1.find(
        "requires (true && std::is_convertible_v<CPP2_TYPEOF(text), "
        "std::add_const_t<std::string>&>)") != std::string::npos);
}

TEST_CASE("emitter source map covers generated and verbatim lines", "[emitter][source-map]") {
    const auto source = cppfrontier::source_text::from_bytes(
        "auto text = R\"(first\nsecond)\";\n"
        "hello: () = \"hello\";\n");
    const auto tokens = cppfrontier::tokenize(source, 3, 4);
    const auto parsed = cppfrontier::parse_cpp2(source, tokens);
    REQUIRE(parsed.diagnostics.empty());
    const auto built = cppfrontier::build_ir(parsed.tree);
    const auto output = test_support::emit_cpp1(built.program, source, tokens, {});
    const auto source_map = output.lowered.line_map();

    const auto maps_line = [&](std::uint32_t generated_line, std::uint32_t source_line) {
        return std::any_of(source_map.begin(), source_map.end(),
            [&](const auto& entry) {
                return entry.first.line == generated_line && entry.second.line == source_line;
            });
    };
    REQUIRE(source_map.size() >= 2);
    // The verbatim lines come first, then `hello`, on its line.
    CHECK(maps_line(source_map.front().first.line, 1));
    CHECK(maps_line(source_map.back().first.line, 3));
}

TEST_CASE("template declarations emit one shared template prefix", "[emitter][templates]") {
    const auto source = cppfrontier::source_text::from_bytes(
        "box: <T: type = int, N: i32 = 3> type = { value: T = (); }\n"
        "values: <T> type == std::vector<T>;\n"
        "identity: <T> (x: T) = x;\n"
        "scale: <N: i32> () = N;\n"
        "v: <N: i32> int = N;\n");
    const auto tokens = cppfrontier::tokenize(source, 1, 6);
    const auto parsed = cppfrontier::parse_cpp2(source, tokens);
    for (const auto& issue : parsed.diagnostics) INFO(issue.code << ": " << issue.message);
    REQUIRE(parsed.diagnostics.empty());
    const auto built = cppfrontier::build_ir(parsed.tree);
    const auto output = test_support::emit_cpp1(built.program, source, tokens, {});

    INFO(output.cpp1);
    CHECK(output.cpp1.find("template<typename T = int, int N = 3> struct box") != std::string::npos);
    CHECK(output.cpp1.find("template<typename T> using values = std::vector<T>;") != std::string::npos);
    CHECK(output.cpp1.find("template<typename T> auto identity(T const& x) -> decltype(auto)") !=
          std::string::npos);
    CHECK(output.cpp1.find("template<int N> auto scale() -> decltype(auto)") != std::string::npos);
    CHECK(output.cpp1.find("template<int N> int v {N};") != std::string::npos);
}

TEST_CASE("constraints follow the upstream declaration grammar", "[emitter][templates][requires]") {
    const auto source = cppfrontier::source_text::from_bytes(
        "f: <T> () requires std::regular<T> = T();\n"
        "X: <T> type requires std::is_integral_v<T> = { value: T = (); }\n");
    const auto tokens = cppfrontier::tokenize(source, 1, 3);
    const auto parsed = cppfrontier::parse_cpp2(source, tokens);
    REQUIRE(parsed.diagnostics.empty());
    const auto built = cppfrontier::build_ir(parsed.tree);
    const auto output = test_support::emit_cpp1(built.program, source, tokens, {});

    INFO(output.cpp1);
    CHECK(output.cpp1.find("auto f() -> decltype(auto) requires (std::regular<T>)") !=
          std::string::npos);
    CHECK(output.cpp1.find("template<typename T> requires (std::is_integral_v<T>) struct X") !=
          std::string::npos);
}

TEST_CASE("variadic template parameters render before their names", "[emitter][templates][variadic]") {
    const auto source = cppfrontier::source_text::from_bytes(
        "count_types: <Ts...: type> () = sizeof...(Ts);\n");
    const auto tokens = cppfrontier::tokenize(source, 1, 2);
    const auto parsed = cppfrontier::parse_cpp2(source, tokens);
    REQUIRE(parsed.diagnostics.empty());
    const auto built = cppfrontier::build_ir(parsed.tree);
    const auto output = test_support::emit_cpp1(built.program, source, tokens, {});

    INFO(output.cpp1);
    CHECK(output.cpp1.find("template<typename ...Ts>") != std::string::npos);
}

TEST_CASE("unnamed template parameters receive deterministic names", "[emitter][templates]") {
    const auto source = cppfrontier::source_text::from_bytes("f: <_: i32, _: i32> () = 0;\n");
    const auto tokens = cppfrontier::tokenize(source, 1, 2);
    const auto parsed = cppfrontier::parse_cpp2(source, tokens);
    REQUIRE(parsed.diagnostics.empty());
    const auto built = cppfrontier::build_ir(parsed.tree);
    const auto output = test_support::emit_cpp1(built.program, source, tokens, {});

    INFO(output.cpp1);
    CHECK(output.cpp1.find("template<int UnnamedTemplateParam1, int UnnamedTemplateParam2>") !=
          std::string::npos);
}

namespace {
auto translated(const char* source) -> std::string {
    const auto result =
        cppfrontier::translator{}.translate_source(source, test_support::with_headers());
    for (const auto& diagnostic : result.diagnostics) UNSCOPED_INFO(diagnostic.message);
    REQUIRE_FALSE(result.has_errors());
    return result.cpp1;
}
}

TEST_CASE("a Cpp1 using-directive in a mixed file is a Cpp1 line", "[emitter][review]") {
    const auto cpp1 = translated(
        "#include <iostream>\n"
        "f: () = { }\n"
        "using namespace std;\n"
        "main: () = { cout << 1; }\n");
    CHECK(cpp1.find("using namespace std;") != std::string::npos);
}

TEST_CASE("function declarations after a using-directive follow it", "[emitter][review]") {
    for (const auto* directive : {"using namespace std;\n", "using std::_;\n"}) {
        const auto cpp1 = translated(
            (std::string{"#include <string>\n"} + directive + "f: (x: string) = { }\n").c_str());
        CHECK(cpp1.find("auto f(cpp2::impl::in<string> x) -> void;") >
              cpp1.find("using namespace std;"));
    }
}

TEST_CASE("function declarations naming what Cpp1 lines declare follow those lines",
          "[emitter][review]") {
    const auto cpp1 = translated(
        "namespace q { template<typename T> concept cq = true; using I = int; }\n"
        "using q::cq;\n"
        "n: namespace = { c: <T> concept = true; }\n"
        "ns: namespace == n;\n"
        "p: (x: int) = { }\n"
        "using namespace n;\n"
        "g: (x: _ is cq) = { }\n"
        "h: (x: q::I) = { }\n"
        "k: (x: _ is ns::c) = { }\n"
        "m: (x: _ is c) = { }\n");
    const auto after = [&](std::string_view declaration, std::string_view line) {
        const auto found = cpp1.find(declaration);
        return found != std::string::npos && found > cpp1.find(line);
    };
    CHECK(after("auto g(cq auto const& x) -> void;", "using q::cq;"));
    CHECK(after("auto h(cpp2::impl::in<q::I> x) -> void;", "namespace q {"));
    CHECK(after("auto k(ns::c auto const& x) -> void;", "namespace ns = n;"));
    CHECK(after("auto m(c auto const& x) -> void;", "using namespace n;"));
}

TEST_CASE("a parameter named like a later namespace-scope object does not order the declaration after it",
          "[emitter][review]") {
    const auto cpp1 = translated(
        "s: type = { }\n"
        "f: (x: int) = { }\n"
        "x: int = 0;\n"
        "g: (y: int = x) = { }\n");
    CHECK(cpp1.find("auto f(cpp2::impl::in<int> x) -> void;") < cpp1.find("extern int x;"));
    CHECK(cpp1.find("auto g(cpp2::impl::in<int> y = x) -> void;") > cpp1.find("extern int x;"));
}

TEST_CASE("a concept in a namespace keeps its expression", "[emitter][review]") {
    const auto cpp1 = translated("n: namespace = { c: <T> concept = true; }\n");
    CHECK(cpp1.find("template<typename T> concept c = true;") != std::string::npos);
}

TEST_CASE("consecutive Cpp1 lines are copied without #line between them", "[emitter][hunt]") {
    const auto cpp1 = translated(
        "#define ADD(a, b) ((a) + (b))\n"
        "f: () -> int = 1;\n"
        "int total = ADD(1,\n"
        "                2);\n"
        "/* a\n"
        "*/ int z = 3;\n"
        "main: () = { }\n");
    CHECK(cpp1.find("int total = ADD(1,\n                2);\n/* a\n*/ int z = 3;\n") !=
          std::string::npos);
}

TEST_CASE("a function naming what a Cpp1 line before it may declare follows it",
          "[emitter][hunt]") {
    const auto cpp1 = translated(
        "#include <string>\n"
        "first: () = { }\n"
        "#define MAKE(n) struct n { }\n"
        "MAKE(Made);\n"
        "f: (m: Made) = { }\n"
        "g: (s: std::string, o: Other) = { }\n"
        "#include <regex>\n"
        "h: (x: int, r: std::regex) = { }\n"
        "k: (x: int) = { }\n");
    const auto made = cpp1.find("MAKE(Made);");
    CHECK(cpp1.find("auto f(cpp2::impl::in<Made> m) -> void;") > made);
    CHECK(cpp1.find("auto h(cpp2::impl::in<int> x, cpp2::impl::in<std::regex> r) -> void;") >
          cpp1.find("#include <regex>"));
}

TEST_CASE("a using-declaration of a function moves ahead of an earlier use, not past a Cpp1 line",
          "[emitter][hunt]") {
    const auto cpp1 = translated(
        "M: namespace = { f: (x: int) -> int == x * 2; g: (x: int) -> int == x; }\n"
        "K: int == f(2);\n"
        "J: int == g(2);\n"
        "namespace M { constexpr int g(double) { return 1; } }\n"
        "using M::f;\n"
        "using M::g;\n");
    CHECK(cpp1.find("using M::f;") < cpp1.find("inline constexpr int K"));
    CHECK(cpp1.find("using M::g;") > cpp1.find("constexpr int g(double)"));
}

TEST_CASE("an explicit instantiation follows the template's out-of-line definitions",
          "[emitter][hunt]") {
    const auto cpp1 = translated(
        "box: <T> type = { public v: T = (); get: (this) -> T = v; }\n"
        "template struct box<int>;\n"
        "f: <T> (x: T) -> T = x + 1;\n"
        "template int f<int>(int const&);\n"
        "extern template struct box<long>;\n"
        "main: () = { }\n");
    CHECK(cpp1.find("box<T>::get() const&") < cpp1.find("template struct box<int>;"));
    CHECK(cpp1.find("auto f(T const& x) -> T {") < cpp1.find("template int f<int>"));
}

TEST_CASE("a Cpp1 specialization in std follows the later function it calls", "[emitter][hunt]") {
    const auto cpp1 = translated(
        "#include <functional>\n"
        "first: () = { }\n"
        "template<> struct std::hash<int*> { std::size_t operator()(int*) const { return mix(1); } };\n"
        "namespace std { }\n"
        "mix: (a: int) -> std::size_t = 1u;\n");
    CHECK(cpp1.find("auto mix(cpp2::impl::in<int> a) -> std::size_t;") <
          cpp1.find("template<> struct std::hash"));
}

TEST_CASE("an #include with spaces after # is an include", "[emitter][hunt]") {
    const auto cpp1 = translated(
        "first: () = { }\n"
        "#ifndef NONE\n"
        "#  include \"mine.h\"\n"
        "#  include \"other.h2\"\n"
        "#endif\n"
        "f: (m: Mine) = { }\n");
    CHECK(cpp1.find("auto f(cpp2::impl::in<Mine> m) -> void;") > cpp1.find("#  include \"mine.h\""));
    CHECK(cpp1.find("#  include \"other.h\"") != std::string::npos);
}

TEST_CASE("an include of a .h2 file may end with a comment or a carriage return", "[emitter][hunt]") {
    const auto cpp1 = translated(
        "#include \"a.h2\" // first\n"
        "f: () = { }\n"
        "#include \"b.h2\"  /* second */\n"
        "#include \"c.h2\"\r\n");
    CHECK(cpp1.find("#include \"a.h\" // first") != std::string::npos);
    CHECK(cpp1.find("#include \"b.h\"  /* second */") != std::string::npos);
    CHECK(cpp1.find("#include \"c.h\"") != std::string::npos);
    auto options = test_support::with_headers();
    options.pure_cpp2 = true;
    CHECK_FALSE(cppfrontier::translator{}.translate_source(
        "#include \"a.h2\" // first\nf: () = { }\n", options).has_errors());
}

TEST_CASE("a header's definitions outside a class are inline", "[emitter][hunt]") {
    const auto source =
        "f: (x: int) -> int = x;\n"
        "g: <T> (x: T) -> T = x;\n"
        "v: @value type = { public n: int = 0; m: (this) -> int = n; }\n"
        "c: @copyable type = { public n: int = 0; operator++: (inout this) -> forward c = { n++; return this; } }\n"
        "u: @union type = { i: int; }\n"
        "o: int = 1;\n"
        "k: int == 2;\n"
        "n: namespace = { s: std::string = \"s\"; h: () -> int = 3; }\n"
        "main: () = { }\n";
    auto options = cppfrontier::translation_options{};
    options.line_directives = false;
    options.header_guard = "LIB_H_CPP2";
    const auto result = cppfrontier::translator{}.translate_source(source, options);
    REQUIRE_FALSE(result.has_errors());
    const auto& header = result.cpp1;
    for (const auto* text : {
             "[[nodiscard]] inline auto f(cpp2::impl::in<int> x) -> int { return x; }",
             "template<typename T> [[nodiscard]] inline auto g(T const& x) -> T { return x; }",
             "[[nodiscard]] inline auto v::m() const& -> int { return n; }",
             "v([[maybe_unused]] v const& that) = default;",
             "inline auto c::operator++()& -> c&  {",
             "inline auto c::operator++([[maybe_unused]] int unnamed_param_2)& -> c {",
             "inline u::~u() noexcept {",
             "inline int o {1};",
             "inline constexpr int k {2};",
             "inline std::string s {\"s\"};",
             "[[nodiscard]] inline auto h() -> int { return 3; }",
             "auto main() -> int  {"}) {
        CHECK(header.find(text) != std::string::npos);
    }
    CHECK(header.find("inline auto main") == std::string::npos);
    options.header_guard.clear();
    const auto source_file = cppfrontier::translator{}.translate_source(source, options).cpp1;
    CHECK(source_file.find("[[nodiscard]] auto f(cpp2::impl::in<int> x) -> int { return x; }") !=
          std::string::npos);
    CHECK(source_file.find("int o {1};") != std::string::npos);
    CHECK(source_file.find("inline int") == std::string::npos);
}

TEST_CASE("members of a type in an anonymous namespace are defined inline", "[emitter][hunt]") {
    auto options = cppfrontier::translation_options{};
    options.line_directives = false;
    const auto result = cppfrontier::translator{}.translate_source(
        "_: namespace = {\n"
        "    a: type = { m: (this) -> int = 1; b: type = { m: (this) -> int = 2; } }\n"
        "    n: namespace = { c: <T> type = { m: (this) -> int = 3; } }\n"
        "    f: () -> int = 4;\n"
        "}\n"
        "d: type = { m: (this) -> int = 5; }\n"
        "main: () = { }\n", options);
    REQUIRE_FALSE(result.has_errors());
    const auto& cpp1 = result.cpp1;
    for (const auto* text : {"[[nodiscard]] inline auto a::m() const& -> int { return 1; }",
                             "[[nodiscard]] inline auto a::b::m() const& -> int { return 2; }",
                             "[[nodiscard]] inline auto c<T>::m() const& -> int { return 3; }",
                             "[[nodiscard]] auto f() -> int { return 4; }",
                             "[[nodiscard]] auto d::m() const& -> int { return 5; }"}) {
        CHECK(cpp1.find(text) != std::string::npos);
    }
}

TEST_CASE("a header without Cpp2 has its guard", "[emitter][hunt]") {
    auto options = test_support::with_headers();
    options.header_guard = "P_2EH2_CPP2";
    const auto result = cppfrontier::translator{}.translate_source(
        "#include \"a.h2\"\ninline int one() { return 1; }", options);
    REQUIRE_FALSE(result.has_errors());
    CHECK(result.cpp1 == "#ifndef P_2EH2_CPP2\n#define P_2EH2_CPP2\n\n#include \"a.h\"\n"
                         "inline int one() { return 1; }\n#endif\n");
    REQUIRE_FALSE(result.source_map.empty());
    CHECK(result.source_map.front().first.line == 4);
    CHECK(result.source_map.front().second.line == 1);
    // A last line that ends is followed by the `#endif`, with no blank line.
    CHECK(cppfrontier::translator{}.translate_source("int two();\n", options).cpp1 ==
          "#ifndef P_2EH2_CPP2\n#define P_2EH2_CPP2\n\nint two();\n#endif\n");
    CHECK(cppfrontier::translator{}.translate_source("#define TWO \\\n", options).cpp1 ==
          "#ifndef P_2EH2_CPP2\n#define P_2EH2_CPP2\n\n#define TWO \\\n\n#endif\n");
}

TEST_CASE("a file without Cpp2 includes x.h for an #include of x.h2", "[emitter][hunt]") {
    CHECK(translated(
        "#include \"a.h2\"\r\n"
        "#define LINE \\\n"
        "#include \"b.h2\"\n"
        "int f() { return g(); }") ==
        std::string{
        "#include \"a.h\"\n"
        "#define LINE \\\n"
        "#include \"b.h2\"\n"
        "int f() { return g(); }"});
}

TEST_CASE("a repeated #include of the source is copied each time", "[emitter][hunt]") {
    const auto cpp1 = translated(
        "#include \"list.inc\"\n"
        "#include \"list.inc\"\n"
        "f: () = { }\n"
        "#define X 1\n"
        "#include \"list.inc\"\n"
        "#include <iostream>\n"
        "g: () = { std::cout << 1; }\n");
    auto count = 0;
    for (auto at = cpp1.find("#include \"list.inc\""); at != std::string::npos;
         at = cpp1.find("#include \"list.inc\"", at + 1)) {
        ++count;
    }
    CHECK(count == 3);
    CHECK(cpp1.find("#include <iostream>", cpp1.find("#include <iostream>") + 1) ==
          std::string::npos);
}

TEST_CASE("a static member of a dependent base is named through the base, others through this",
          "[emitter][hunt]") {
    // Clang rejects `this->k` in a constant expression such as a template argument.
    const auto cpp1 = translated(
        "get: <N: int> () -> int = N;\n"
        "b: @struct <U> type = { k: int == 4; v: U = 1; s: () -> int = 2; m: (this) -> int = 3; }\n"
        "d: @struct <T> type = {\n"
        "    this: b<T> = ();\n"
        "    f: (this) -> int = get<k>() + v + s() + m();\n"
        "}\n");
    CHECK(cpp1.find("return get<b<T>::k>() + this->v + b<T>::s() + this->m(); }") !=
          std::string::npos);
}

TEST_CASE("no deduction guide is emitted that cannot deduce a template parameter",
          "[emitter][hunt]") {
    const auto cpp1 = translated(
        "E: <T: type> type = {\n"
        "    public v: T;\n"
        "    operator=: (out this, forward x: T = T()) = { v = x; }\n"
        "}\n"
        "F: <T: type, U: type> type = {\n"
        "    public a: T; public b: U;\n"
        "    operator=: (out this, forward x: T, forward y: U = U()) = { a = x; b = y; }\n"
        "}\n"
        "G: <T: type, U: type = int> type = {\n"
        "    public a: T;\n"
        "    operator=: <V: type = int> (out this, forward x: T, v: V = 0) = { a = x; }\n"
        "}\n"
        "H: <T: type> type = {\n"
        "    public v: T::value_type = ();\n"
        "    operator=: (out this, forward x: T::value_type) = { v = x; }\n"
        "}\n");
    CHECK(cpp1.find("E() -> E<T>;") == std::string::npos);
    CHECK(cpp1.find("template<typename T> explicit E(T const& x) -> E<T>;") != std::string::npos);
    CHECK(cpp1.find("F(T const& x) -> F<T, U>;") == std::string::npos);
    CHECK(cpp1.find("explicit F(T const& x, U const& y) -> F<T, U>;") != std::string::npos);
    CHECK(cpp1.find("G(T const& x) -> G<T, U>;") != std::string::npos);
    CHECK(cpp1.find("-> H<T>;") == std::string::npos);
}
