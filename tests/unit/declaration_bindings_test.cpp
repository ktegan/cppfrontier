#include <catch2/catch_all.hpp>
#include <cppfrontier/translator.hpp>

#include <string>
#include <vector>

#include "../../src/declaration_bindings.hpp"

namespace {

using namespace cppfrontier;

struct bound final {
    translation_result result;
    source_text source;
    scope_model scopes;
    declaration_bindings bindings;

    explicit bound(const std::string& text)
        : result{translator{}.translate_source(text)}, source{text}, scopes{result.program},
          bindings{result.program, scopes, result.tokens, source} {
        REQUIRE_FALSE(result.has_errors());
    }

    // The bindings of the declaration `name`, at any depth, spelled `spelled`.
    auto of(std::string_view name, std::string_view spelled) const
        -> std::vector<declaration_binding> {
        auto found = std::vector<declaration_binding>{};
        const auto visit = [&](const auto& self, const std::vector<ir_declaration>& list) -> void {
            for (const auto& value : list) {
                if (value.name == name) {
                    for (const auto& binding : bindings.of(value.symbol)) {
                        if (binding.name->name == spelled) found.push_back(binding);
                    }
                }
                self(self, value.members);
            }
        };
        visit(visit, result.program.declarations);
        return found;
    }

    auto one(std::string_view name, std::string_view spelled) const -> declaration_binding {
        const auto found = of(name, spelled);
        REQUIRE(found.size() == 1);
        return found.front();
    }
};

}

TEST_CASE("bindings record what each piece of a declaration needs", "[bindings]") {
    const auto program = bound{
        "holder: type = { p: *node; n: node = (); }\n"
        "node: type = { public v: int = 0; }\n"
        "k: int == 3;\n"
        "late: () -> _ = 4;\n"
        "twice: (x: int) -> int == x * k;\n"
        "f: (n: node) -> int = late() + twice(1) + n.v;\n"
        "g: <T: type = node> () -> int == twice(k);\n"
        "x: int = k + late();\n"};
    const auto pointer = program.one("p", "node");
    CHECK(pointer.kind == binding_kind::declaration);
    CHECK(pointer.piece == binding_piece::type);
    CHECK(pointer.need == binding_need::declared);
    CHECK(program.one("n", "node").need == binding_need::complete);
    const auto parameter = program.one("f", "node");
    CHECK(parameter.piece == binding_piece::signature);
    CHECK(parameter.need == binding_need::complete);
    // A deduced result type needs the definition; a run-time call of another
    // function, its declaration; a function body's locals bind locally.
    CHECK(program.one("f", "late").need == binding_need::defined);
    CHECK(program.one("f", "twice").need == binding_need::declared);
    CHECK(program.one("f", "n").kind == binding_kind::local);
    CHECK(program.one("f", "v").name->use == name_use::member);
    // In a constant expression, a function and a constant are needed defined.
    CHECK(program.one("twice", "k").need == binding_need::defined);
    CHECK(program.one("g", "twice").need == binding_need::defined);
    const auto head = program.one("g", "node");
    CHECK(head.piece == binding_piece::template_head);
    CHECK(head.need == binding_need::declared);
    // A namespace object's initializer reads other objects defined.
    const auto read = program.one("x", "k");
    CHECK(read.piece == binding_piece::value);
    CHECK(read.need == binding_need::defined);
}

TEST_CASE("bindings follow scopes, not spellings", "[bindings]") {
    const auto program = bound{
        "#include <vector>\n"
        "size: int = 4;\n"
        "N: namespace = { size: int = 5; t: type = { size: int = 6; get: (this) -> int = size; } }\n"
        "f: (size: int) -> int = size + N::size;\n"
        "g: <T> (x: T) -> T::value_type = x.size() + std::vector<int>().size();\n"};
    const auto member = program.one("get", "size");
    REQUIRE(member.target != nullptr);
    CHECK(member.target->span.begin.line == 3);
    CHECK(member.target->span.begin.column == 45);
    CHECK(program.one("f", "size").kind == binding_kind::local);
    const auto qualified = program.one("f", "N::size");
    REQUIRE(qualified.target != nullptr);
    CHECK(qualified.target->span.begin.column == 18);
    CHECK(program.one("g", "T::value_type").kind == binding_kind::dependent);
    // A call on an object of a template parameter's type may be UFCS of `size`.
    const auto calls = program.of("g", "size");
    REQUIRE(calls.size() == 2);
    CHECK(calls.front().name->use == name_use::maybe_ufcs);
    const auto library = program.one("g", "std::vector");
    CHECK(library.kind == binding_kind::maybe_cpp1);
    CHECK(library.cpp1_line == 1);
}

TEST_CASE("a member named by a contextual keyword binds", "[bindings]") {
    const auto program = bound{
        "item: type = { public next: int = 1; step: () -> int == 2; }\n"
        "f: (x: item) -> int = x.next + item::step();\n"
        "early: type = { next: () -> int == 3; }\n"
        "g: () -> int = early::next();\n"};
    const auto member = program.one("f", "next");
    CHECK(member.name->use == name_use::member);
    REQUIRE(member.target != nullptr);
    CHECK(member.target->span.begin.line == 1);
    const auto qualified = program.one("g", "early::next");
    REQUIRE(qualified.target != nullptr);
    CHECK(qualified.target->kind == scope_model::entry_kind::function);
    CHECK(program.one("g", "early").name->use == name_use::qualifier);
}

TEST_CASE("a capture and an interpolation bind where they are read", "[bindings]") {
    const auto program = bound{
        "later: int = 2;\n"
        "f: () -> std::string = {\n"
        "    l := :() -> int = later$;\n"
        "    return \"(l())$ (later)$\";\n"
        "}\n"};
    auto origins = std::vector<name_origin>{};
    for (const auto& binding : program.of("f", "later")) {
        CHECK(binding.kind == binding_kind::declaration);
        origins.push_back(binding.name->origin);
    }
    CHECK(std::ranges::find(origins, name_origin::capture) != origins.end());
    CHECK(std::ranges::find(origins, name_origin::interpolation) != origins.end());
}

TEST_CASE("a qualifier finds a namespace or type that a local hides", "[bindings]") {
    const auto program = bound{
        "N: namespace = { k: int == 1; }\n"
        "f: () -> int = { N := 2; return N + N::k; }\n"};
    for (const auto& binding : program.of("f", "N")) {
        if (binding.name->use == name_use::qualifier) {
            CHECK(binding.kind == binding_kind::declaration);
        }
        else {
            CHECK(binding.kind == binding_kind::local);
        }
    }
    CHECK(program.of("f", "N").size() == 2);
}

TEST_CASE("a name a Cpp1 line declares binds to that declaration", "[bindings]") {
    const auto program = bound{
        "namespace lib { struct widget { int n = 1; }; }\n"
        "constexpr int limit = 3;\n"
        "f: () -> int == limit;\n"
        "g: (w: lib::widget) -> int = w.n;\n"};
    const auto constant = program.one("f", "limit");
    CHECK(constant.kind == binding_kind::cpp1);
    CHECK(constant.cpp1_line == 2);
    CHECK(constant.need == binding_need::defined);
    const auto type = program.one("g", "lib::widget");
    CHECK(type.kind == binding_kind::cpp1);
    CHECK(type.cpp1_line == 1);
    CHECK(type.need == binding_need::complete);
}

TEST_CASE("a template that qualifies a name or a Cpp1 line specializes is seen", "[bindings]") {
    const auto program = bound{
        "tz: <T> type = { public inner: type == T; }\n"
        "w: <T> type = { public t: T = (); }\n"
        "B: <T> type = { public m: T = (); }\n"
        "template<> class B<int> { public: int m = -1; };\n"
        "a: type == tz<int>::inner;\n"
        "b: type == tz<int>;\n"
        "k: type == decltype(w<long>().t);\n"
        "A: type == B<int>;\n"};
    // A member of a specialization needs the template complete.
    CHECK(program.one("a", "tz").need == binding_need::complete);
    CHECK(program.one("b", "tz").need == binding_need::declared);
    // So does the operand of an alias's `decltype` that names a member.
    CHECK(program.one("k", "w").need == binding_need::complete);
    // A Cpp1 line that declares a specialization of a template is seen.
    CHECK(program.one("A", "B").cpp1_line == 4);
    CHECK(program.one("b", "tz").cpp1_line == 0);
}

TEST_CASE("a declaration a metafunction generated binds by lookup inside it", "[bindings]") {
    const auto program = bound{
        "E: @enum type = { a; b; }\n"
        "node: @struct type = { v: int = 0; }\n"
        "P: @value type = { public n: node = (); operator=: (out this, x: node) = { n = x; } }\n"};
    const auto enumerator = program.of("to_string_impl", "E::a");
    REQUIRE(enumerator.size() == 1);
    REQUIRE(enumerator.front().target != nullptr);
    CHECK(enumerator.front().target->name == "a");
    CHECK(enumerator.front().piece == binding_piece::body);
    // Its result type, and its enumerators' qualifier.
    auto results = 0;
    for (const auto& binding : program.of("from_string", "E")) {
        CHECK(binding.need == binding_need::complete);
        if (binding.name->use == name_use::name) {
            CHECK(binding.piece == binding_piece::signature);
            ++results;
        }
    }
    CHECK(results == 1);
    // The assignment generated from a constructor binds its parameters and members there.
    auto parameters = 0;
    for (const auto& binding : program.of("operator=", "x")) {
        if (binding.kind == binding_kind::local) ++parameters;
    }
    CHECK(parameters >= 2);
}

TEST_CASE("an unevaluated operand and a requirement need less", "[bindings]") {
    const auto program = bound{
        "#include <unordered_map>\n"
        "node: type = { public v: int = 0; }\n"
        "hasher: @struct type = { operator(): (this, n: int) -> size_t = 0; }\n"
        "z: i16 = 0;\n"
        "f: () -> int == sizeof(decltype(z));\n"
        "C: <T> concept = requires(t: T) { { t.g() } -> std::convertible_to<node>; };\n"
        "U: @union type = { p: std::shared_ptr<node>; i: int; }\n"
        "M: type = { m: std::unordered_map<int, node, hasher> = (); }\n"
        "sq: (x: int) -> int == x * x;\n"
        "fits: <N: int> concept = requires { typename std::integral_constant<int, sq(N)>; };\n"};
    // `decltype` does not evaluate its operand.
    CHECK(program.one("f", "z").need == binding_need::declared);
    // A requirement is checked where the constraint is satisfied.
    CHECK(program.one("C", "node").need == binding_need::declared);
    // A template argument in it is a constant.
    CHECK(program.one("fits", "sq").need == binding_need::defined);
    // The storage of a union holds each alternative whole: a pointer to `node`.
    for (const auto& binding : program.of("_storage", "node")) {
        CHECK(binding.need == binding_need::declared);
    }
    // A container holds its hasher whole, not its elements.
    CHECK(program.one("m", "hasher").need == binding_need::complete);
    CHECK(program.one("m", "node").need == binding_need::declared);
}

TEST_CASE("a declaration whose value a metafunction replaced binds that value", "[bindings]") {
    auto options = translation_options{};
    options.experiments.enable("trait");
    auto result = translator{}.translate_source(
        "Rect: type = { public w: int = 0; }\n"
        "Shape: @trait type = { bounds: (this) -> Rect; }\n"
        "f: (x: int) = { g := :() = x$; }\n", options);
    REQUIRE_FALSE(result.has_errors());
    const auto source = source_text{""};
    const auto scopes = scope_model{result.program};
    const auto bindings = declaration_bindings{result.program, scopes, result.tokens, source};
    for (const auto& value : result.program.declarations) {
        if (value.name != "Shape") continue;
        auto calls = 0;
        for (const auto& binding : bindings.of(value.symbol)) {
            CHECK(binding.name->name != "Rect");
            // A generated declaration holds no capture of a function expression.
            CHECK(binding.name->use != name_use::capture);
            if (binding.name->name == "Shape_calls") ++calls;
        }
        CHECK(calls == 1);
    }
}

TEST_CASE("a member a metafunction generated with its type's span and a generated base bind",
          "[bindings]") {
    auto options = translation_options{};
    options.experiments.enable("trait");
    options.experiments.enable("delegate");
    const auto text = std::string{
        "Counter: type = { Kind: type == int; n: Kind = 0; get: (this) -> Kind = n; }\n"
        "Service: @delegate<counter> type = { counter: Counter = (); }\n"
        "Shape: @trait type = { area: (this) -> double; }\n"};
    auto result = translator{}.translate_source(text, options);
    REQUIRE_FALSE(result.has_errors());
    const auto source = source_text{text};
    const auto scopes = scope_model{result.program};
    const auto bindings = declaration_bindings{result.program, scopes, result.tokens, source};
    auto kinds = 0;
    auto bases = 0;
    const auto visit = [&](const auto& self, const std::vector<ir_declaration>& list) -> void {
        for (const auto& value : list) {
            self(self, value.members);
            for (const auto& binding : bindings.of(value.symbol)) {
                const auto* target = binding.target;
                // `@delegate`'s forwarding `get` names the member's result type, qualified.
                if (value.name == "get" && binding.name->name.ends_with("::Kind") &&
                    target != nullptr && target->name == "Kind" &&
                    binding.piece == binding_piece::signature) {
                    ++kinds;
                }
                // `@trait`'s model holds its interface as a base.
                if (value.name == "this" && target != nullptr && target->name == "__cpp2_interface") {
                    CHECK(binding.need == binding_need::complete);
                    ++bases;
                }
            }
        }
    };
    visit(visit, result.program.declarations);
    CHECK(kinds == 1);
    CHECK(bases == 1);
}

TEST_CASE("a UFCS call calls a function object where it is written outside function bodies",
          "[bindings]") {
    const auto program = bound{
        "sq: (n: int) -> int == n * n;\n"
        "k: int = 2.sq();\n"
        "f: (n: int = 3.sq(), g: std::function<int()> = :() -> int = 4.sq();) -> int = n.sq();\n"
        "X: <T> type requires (5.sq() == 25) = {\n"
        "    c: int == 6.sq();\n"
        "    m: int = 7.sq();\n"
        "    h: std::function<int()> = :() -> int = 8.sq();\n"
        "}\n"
        "C: <T> concept = 9.sq() == 81;\n"
        "main: () = { x := 10.sq(); y := :() -> int = 11.sq(); }\n"
        "color: @enum<int> type = { red := 12.sq(); }\n"};
    const auto objects = [&](std::string_view name) {
        auto result = std::vector<bool>{};
        for (const auto& binding : program.of(name, "sq")) result.push_back(binding.function_object);
        return result;
    };
    CHECK(objects("k") == std::vector{true});
    // A default argument and the body of a function expression in one, not a body.
    CHECK(objects("f") == std::vector{true, true, false});
    CHECK(objects("X") == std::vector{true});
    CHECK(objects("c") == std::vector{true});
    // A data member's initializer is its type's constructors'.
    CHECK(objects("m") == std::vector{false});
    CHECK(objects("h") == std::vector{false});
    CHECK(objects("C") == std::vector{true});
    CHECK(objects("main") == std::vector{false, false});
    // An enumerator's value is a constant's, bound where the user wrote it.
    CHECK(objects("red") == std::vector{true});
    CHECK(program.one("red", "sq").name->span.begin.line == 11);
    CHECK(program.of("color", "sq").empty());
}

TEST_CASE("a template argument is held where the program's template holds its parameter",
          "[bindings]") {
    const auto program = bound{
        "#include <memory>\n"
        "#include <optional>\n"
        "holder: type = {\n"
        "    b: box<leaf> = ();\n"
        "    p: ptrbox<leaf> = ();\n"
        "    w: wrap<leaf> = ();\n"
        "    o: opt<leaf> = ();\n"
        "    s: self<leaf> = ();\n"
        "}\n"
        "box: <T: type> type = { t: T = (); }\n"
        "ptrbox: <T: type> type = { p: std::shared_ptr<T> = (); }\n"
        "wrap: <T: type> type = { b: box<T> = (); }\n"
        "opt: <T: type> type == std::optional<T>;\n"
        "self: <T: type> type = { n: std::shared_ptr<self<T>> = (); }\n"
        "leaf: type = { public k: int = 7; }\n"};
    const auto held = [&](std::string_view member) {
        const auto binding = program.one(member, "leaf");
        return binding.held && binding.need == binding_need::complete;
    };
    CHECK(held("b"));
    CHECK_FALSE(held("p"));
    CHECK(program.one("p", "leaf").need == binding_need::declared);
    // Through another template of the program, and an alias template.
    CHECK(held("w"));
    CHECK(held("o"));
    // A template that holds itself only behind a pointer holds nothing.
    CHECK_FALSE(held("s"));
    CHECK(program.one("opt", "std::optional").held);
}

TEST_CASE("lookup follows a chain of aliases of any length", "[bindings][scope]") {
    auto text = std::string{"N0: namespace = { f: () -> int = 1; }\nT0: type = { public v: int = 0; }\n"};
    for (auto index = 1; index <= 12; ++index) {
        const auto at = std::to_string(index);
        const auto before = std::to_string(index - 1);
        text += "N" + at + ": namespace == N" + before + ";\nT" + at + ": type == T" + before + ";\n";
    }
    text += "main: () -> int = { t: T12 = (); return N12::f() + t.v; }\n";
    const auto result = translator{}.translate_source(text);
    for (const auto& diagnostic : result.diagnostics) INFO(diagnostic.message);
    REQUIRE_FALSE(result.has_errors());
    const auto scopes = scope_model{result.program};
    const auto point = scopes.inside(result.program.declarations.back().symbol);
    const auto* alias = scopes.lookup("T12", point);
    REQUIRE(alias != nullptr);
    const auto* type = scopes.aliased(*alias);
    REQUIRE(type != nullptr);
    CHECK(type->name == "T0");
    const auto* function = scopes.lookup("N12::f", point);
    REQUIRE(function != nullptr);
    CHECK(function->name == "f");
}

TEST_CASE("lookup through a cycle of aliases or using-directives ends", "[bindings][scope]") {
    const auto codes = [](const std::string& text) {
        auto result = std::vector<std::string>{};
        for (const auto& diagnostic : translator{}.translate_source(text).diagnostics) {
            result.push_back(diagnostic.code);
        }
        return result;
    };
    CHECK(codes("A: type == B;\nB: type == A;\nmain: () = { x: A = (); }\n") ==
          std::vector<std::string>{"no-declaration-order"});
    CHECK(codes("A: namespace == B;\nB: namespace == A;\nmain: () -> int = A::f();\n") ==
          std::vector<std::string>{"invalid-namespace-alias", "invalid-namespace-alias"});
    const auto text = std::string{
        "N: namespace = { b: int = 2; }\n"
        "M: namespace = { using N::_; a: int = 1; }\n"
        "N: namespace = { using M::_; }\n"
        "main: () -> int = { return N::a + M::b; }\n"};
    const auto result = translator{}.translate_source(text);
    for (const auto& diagnostic : result.diagnostics) INFO(diagnostic.message);
    REQUIRE_FALSE(result.has_errors());
    const auto scopes = scope_model{result.program};
    const auto point = scopes.inside(result.program.declarations.back().symbol);
    const auto* found = scopes.lookup("N::a", point);
    REQUIRE(found != nullptr);
    CHECK(found->name == "a");
    CHECK(scopes.lookup("M::b", point) != nullptr);
    CHECK(scopes.lookup("N::c", point) == nullptr);
}
