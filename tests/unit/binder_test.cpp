#include <catch2/catch_all.hpp>
#include <cppfrontier/translator.hpp>

#include "../../src/clang/binder.hpp"
#include "test_support.hpp"

#include <algorithm>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace {

using namespace cppfrontier;

auto session() -> const clang_session& {
    static const auto value = clang_session{};
    return value;
}

// A Cpp2 program bound to Clang's AST of its translation.
struct bound final {
    std::string source;
    translation_result result;
    bound_translation translation;

    explicit bound(std::string text, const std::vector<std::string>& experiments = {}) : source{std::move(text)} {
        auto options = translation_options{};
        options.source_path = "binder.cpp2";
        for (const auto& name : experiments) REQUIRE(options.experiments.enable(name));
        result = translator{}.translate_source(source, options);
        REQUIRE_FALSE(result.has_errors());
        translation = bind_translation(session(), result.lowered, "binder.cpp");
        INFO(result.cpp1);
        REQUIRE(translation.facts != nullptr);
        REQUIRE(translation.unit.error_count() == 0);
    }

    [[nodiscard]] auto facts() const -> const clang_facts& { return *translation.facts; }

    // The node of kind `kind` that begins where `text` first does on line `line`.
    [[nodiscard]] auto node(std::uint32_t line, std::string_view text, node_kind kind) const -> cpp2_ref {
        auto begin = std::size_t{0};
        for (auto at = std::uint32_t{1}; at < line; ++at) begin = source.find('\n', begin) + 1;
        const auto found = source.find(text, begin);
        REQUIRE(found != std::string::npos);
        const auto column = static_cast<std::uint32_t>(found - begin + 1);
        for (const auto& value : facts().nodes()) {
            if (value.kind == kind && value.span.begin.line == line && value.span.begin.column == column) {
                return value;
            }
        }
        FAIL("no node at " << line << ":" << column);
        return {};
    }

    // The declaration that begins line `line`.
    [[nodiscard]] auto declaration(std::uint32_t line) const -> cpp2_ref {
        for (const auto& range : result.lowered.main.map) {
            if (range.node.kind == node_kind::declaration && range.node.span.begin.line == line &&
                range.node.span.begin.column == 1) {
                return range.node;
            }
        }
        FAIL("no declaration on line " << line);
        return {};
    }

    [[nodiscard]] auto names(const cpp2_ref& value) const -> std::vector<std::string> {
        return facts().report(value).names;
    }

    [[nodiscard]] auto type_name(const cpp2_ref& value, context_id context = pattern_context) const
        -> std::string {
        const auto type = facts().type_of(value, context);
        return type ? facts().type(*type).cpp2 : std::string{"<none>"};
    }

    [[nodiscard]] auto context_named(const cpp2_ref& entity, const std::string& name) const
        -> std::optional<context_id> {
        for (const auto context : facts().contexts(entity)) {
            if (facts().context_name(context) == name) return context;
        }
        return std::nullopt;
    }
};

auto contains(const std::vector<std::string>& values, const std::string& value) -> bool {
    return std::find(values.begin(), values.end(), value) != values.end();
}

}

TEST_CASE("a UFCS call binds to the member function it calls", "[binder]") {
    const auto program = bound{
        "size_of: (v: std::vector<int>) -> std::size_t = v.size();\n"
        "main: () = { std::cout << size_of(std::vector<int>(2)); }\n"};
    const auto call = program.node(1, "v.size", node_kind::call);
    CHECK(program.facts().report(call).state == binding_state::bound);
    CHECK(contains(program.names(call), "size"));
    const auto callee = program.facts().callee(call, pattern_context);
    REQUIRE(callee.has_value());
    CHECK(callee->member);
}

TEST_CASE("a UFCS call binds to the free function it calls, declared in Cpp2", "[binder]") {
    const auto program = bound{
        "twice: (x: int) -> int = x * 2;\n"
        "use: (y: int) -> int = y.twice();\n"
        "main: () = { std::cout << use(2); }\n"};
    const auto call = program.node(2, "y.twice", node_kind::call);
    CHECK(contains(program.names(call), "twice"));
    const auto callee = program.facts().callee(call, pattern_context);
    REQUIRE(callee.has_value());
    CHECK_FALSE(callee->member);
    REQUIRE(callee->cpp2_declaration.has_value());
    CHECK(callee->cpp2_declaration->span.begin.line == 1);
}

TEST_CASE("a nonlocal UFCS call in a concept binds in its pattern", "[binder]") {
    const auto program = bound{
        "sized: <T> concept = requires (t: T) { t.size(); };\n"
        "main: () = { std::cout << sized<std::string>; }\n"};
    const auto call = program.node(1, "t.size", node_kind::call);
    CHECK(program.facts().report(call).state == binding_state::dependent_only);
}

TEST_CASE("an inspect binds to its lambda's result", "[binder]") {
    const auto program = bound{
        "name: (x: int) -> std::string = inspect x -> std::string {\n"
        "    is 1 = \"one\";\n"
        "    is _ = \"other\";\n"
        "};\n"
        "main: () = { std::cout << name(1); }\n"};
    const auto inspect = program.node(1, "inspect", node_kind::inspect);
    CHECK(program.facts().report(inspect).state == binding_state::bound);
    CHECK(program.type_name(inspect) == "std::string");
}

TEST_CASE("is and as bind to the functions they lower to", "[binder]") {
    const auto program = bound{
        "test: (x: int) -> bool = x is int;\n"
        "widen: (x: int) -> long = x as long;\n"
        "main: () = { std::cout << test(1) << widen(2); }\n"};
    const auto is = program.node(1, "x is", node_kind::is_as);
    CHECK(program.facts().report(is).state == binding_state::bound);
    const auto as = program.node(2, "x as", node_kind::is_as);
    CHECK(program.facts().report(as).state == binding_state::bound);
    CHECK(program.type_name(as) == "i64");
}

TEST_CASE("a member initialized in a constructor binds to the member", "[binder]") {
    const auto program = bound{
        "counter: type = {\n"
        "    count: int = 0;\n"
        "    operator=: (out this, start: int) = { count = start; }\n"
        "}\n"
        "main: () = { c: counter = 3; _ = c; }\n"};
    const auto member = program.node(3, "count =", node_kind::name);
    CHECK(program.facts().report(member).state == binding_state::bound);
    const auto declaration = program.facts().declaration(member, pattern_context);
    REQUIRE(declaration.has_value());
    CHECK(program.facts().decl(*declaration).qualified_name == "counter::count");
}

TEST_CASE("a template's value parameter binds in each instantiation", "[binder]") {
    const auto program = bound{
        "scaled: <N: int> (x: int) -> int = x * N;\n"
        "main: () = { std::cout << scaled<2>(1) << scaled<3>(1); }\n"};
    const auto function = program.declaration(1);
    CHECK(program.context_named(function, "scaled<2>").has_value());
    CHECK(program.context_named(function, "scaled<3>").has_value());
    const auto value = program.node(1, "N;", node_kind::name);
    CHECK(program.facts().report(value).state == binding_state::bound);
    CHECK(contains(program.names(value), "N"));
}

TEST_CASE("a capture binds to the lambda's capture", "[binder]") {
    const auto program = bound{
        "next: (x: int) -> int = :() -> int = x$ + 1;();\n"
        "main: () = { std::cout << next(1); }\n"};
    const auto capture = program.node(1, "x$", node_kind::capture);
    CHECK(program.facts().report(capture).state == binding_state::bound);
    // A copy captured by a lambda that is not mutable.
    CHECK(program.type_name(capture) == "const int");
}

TEST_CASE("each instantiation is a context with its own types", "[binder]") {
    const auto program = bound{
        "show: <T> (v: T) -> T = v;\n"
        "main: () = { std::cout << show(1) << show(2.0); }\n"};
    const auto function = program.declaration(1);
    const auto contexts = program.facts().contexts(function);
    REQUIRE(contexts.size() == 3);
    CHECK(contexts.front() == pattern_context);
    const auto integer = program.context_named(function, "show<int>");
    const auto real = program.context_named(function, "show<double>");
    REQUIRE(integer.has_value());
    REQUIRE(real.has_value());
    const auto value = program.node(1, "v;", node_kind::name);
    CHECK(program.type_name(value, *integer) == "const int");
    CHECK(program.type_name(value, *real) == "const double");
    // The pattern's answer is dependent, so unknown.
    CHECK_FALSE(program.facts().type_of(value, pattern_context).has_value());
}

TEST_CASE("a pack's parameter binds to each of its elements", "[binder]") {
    const auto program = bound{
        "sum: <Ts...> (args...: Ts) -> int = (0 + ... + args);\n"
        "main: () = { std::cout << sum(1, 2L); }\n"};
    const auto function = program.declaration(1);
    const auto instantiation = program.context_named(function, "sum<int, i64>");
    auto names = std::string{};
    for (const auto context : program.facts().contexts(function)) names += program.facts().context_name(context) + "\n";
    INFO(names);
    REQUIRE(instantiation.has_value());
    const auto use = program.node(1, "args)", node_kind::name);
    CHECK(program.facts().report(use).pack);
    const auto types = program.facts().pack(use, *instantiation);
    REQUIRE(types.size() == 2);
    CHECK(program.facts().type(types[0]).cpp2 == "const int");
    CHECK(program.facts().type(types[1]).cpp2 == "const i64");
}

TEST_CASE("types print in Cpp2", "[binder]") {
    const auto program = bound{
        "main: () = {\n"
        "    n: i64 = 1;\n"
        "    p: *const i64 = n&;\n"
        "    v: std::vector<i64> = ();\n"
        "    std::cout << p* + v.ssize();\n"
        "}\n"};
    CHECK(program.type_name(program.node(5, "p*", node_kind::name)) == "*const i64");
    CHECK(program.type_name(program.node(5, "v.", node_kind::name)) == "std::vector<i64>");
}

TEST_CASE("a type knows whether it refers to or holds what a view refers into", "[binder]") {
    const auto program = bound{
        "pair_view: @struct type = { name: std::string_view; size: int; }\n"
        "owner: @struct type = { name: std::string; }\n"
        "main: () = {\n"
        "    s: std::string = \"a\";\n"
        "    v: std::string_view = s;\n"
        "    o: std::optional<std::string_view> = v;\n"
        "    p: pair_view = (v, 1);\n"
        "    w: owner = (s);\n"
        "    u: std::unique_ptr<int> = ();\n"
        "    std::cout << s << v << o.has_value() << p.size << w.name << u.get();\n"
        "}\n"};
    const auto type = [&](std::uint32_t line, std::string_view name) -> const type_info& {
        const auto found = program.facts().type_of(program.node(line, name, node_kind::local), pattern_context);
        REQUIRE(found.has_value());
        return program.facts().type(*found);
    };
    CHECK(type(4, "s").holds);
    CHECK(type(4, "s").owner);
    CHECK_FALSE(type(4, "s").refers);
    CHECK(type(5, "v").refers);
    CHECK_FALSE(type(5, "v").holds);
    const auto& optional = type(6, "o");
    CHECK(optional.refers);
    REQUIRE(optional.arguments.size() == 1);
    CHECK(program.facts().type(optional.arguments[0]).refers);
    const auto& aggregate = type(7, "p");
    CHECK(aggregate.refers);
    CHECK_FALSE(aggregate.holds);
    REQUIRE(aggregate.elements.size() == 2);
    CHECK(program.facts().type(aggregate.elements[0]).refers);
    CHECK(type(8, "w").holds);
    CHECK_FALSE(type(8, "w").owner);
    CHECK_FALSE(type(9, "u").refers);
}

TEST_CASE("whether a type refers follows its marked or inferred category", "[binder]") {
    const auto program = bound{
        "#include \"cpp2borrow.h\"\n"
        "struct my_ptr { int* p; explicit my_ptr(int v); ~my_ptr(); int& operator*() const; };\n"
        "struct view_ptr { std::string_view* p; ~view_ptr(); std::string_view& operator*() const; };\n"
        "struct named_ref { int* p; std::string name; };\n"
        "struct CPP2_ERASES callback { void* state; };\n"
        "struct cursor { int* p; int& operator*() const; cursor& operator++(); };\n"
        "main: () = {\n"
        "    a: my_ptr = (1);\n"
        "    b: view_ptr = ();\n"
        "    c: named_ref = ();\n"
        "    d: callback = ();\n"
        "    e: std::unique_ptr<std::string_view> = ();\n"
        "    f: std::shared_ptr<int> = ();\n"
        "    g: std::function<void()> = ();\n"
        "    h: std::initializer_list<int> = (1, 2);\n"
        "    i: cursor = ();\n"
        "    std::cout << a* << b*.size() << c.name << d.state << e.get() << f.get() << g.operator bool() << h.size() << i.p;\n"
        "}\n"};
    const auto type = [&](std::uint32_t line, std::string_view name) -> const type_info& {
        const auto found = program.facts().type_of(program.node(line, name, node_kind::local), pattern_context);
        REQUIRE(found.has_value());
        return program.facts().type(*found);
    };
    CHECK_FALSE(type(8, "a").refers);
    CHECK(type(9, "b").refers);
    CHECK(type(10, "c").refers);
    CHECK_FALSE(type(11, "d").refers);
    CHECK(type(11, "d").may_refer);
    CHECK(type(11, "d").erases);
    CHECK(type(12, "e").refers);
    CHECK_FALSE(type(13, "f").refers);
    CHECK_FALSE(type(14, "g").refers);
    CHECK(type(14, "g").may_refer);
    CHECK(type(15, "h").refers);
    CHECK(type(16, "i").refers);
}

TEST_CASE("a class owns what it points to by what its destructor reads", "[binder]") {
    const auto program = bound{
        "void release(int* p);\n"
        "struct frees { int* p; int& operator*() const; ~frees() { delete p; } };\n"
        "struct resets { int* p; int& operator*() const; void reset() { release(p); p = nullptr; } ~resets() { reset(); } };\n"
        "struct hands_on { int* p; int& operator*() const; static void drop(hands_on& h); ~hands_on() { drop(*this); } };\n"
        "struct unseen { int* p; int& operator*() const; ~unseen(); };\n"
        "struct buffer { int* b; int* e; int* cap; int* begin() const; int* end() const; ~buffer() { delete[] b; } };\n"
        "struct empty { int* p; int& operator*() const; ~empty() {} };\n"
        "struct nulls { int* p; int& operator*() const; ~nulls() { p = nullptr; } };\n"
        "struct logs { std::string name; int* p; int& operator*() const; ~logs() { std::cout << name; } };\n"
        "struct range { int* b; int* e; int* begin() const; int* end() const; ~range() {} };\n"
        "struct count { int* n; ~count() { release(n); } };\n"
        "struct shared { int* p; count c; int& operator*() const; };\n"
        "struct named { int* p; std::string name; int& operator*() const; };\n"
        "main: () = {\n"
        "    a: frees = ();\n"
        "    b: resets = ();\n"
        "    c: hands_on = ();\n"
        "    d: unseen = ();\n"
        "    e: buffer = ();\n"
        "    f: empty = ();\n"
        "    g: nulls = ();\n"
        "    h: logs = ();\n"
        "    i: range = ();\n"
        "    j: named = ();\n"
        "    k: shared = ();\n"
        "    l: std::allocator<*int> = ();\n"
        "    std::cout << a.p << b.p << c.p << d.p << e.b << f.p << g.p << h.p << i.b << j.p << k.p;\n"
        "    _ = l;\n"
        "}\n"};
    const auto type = [&](std::uint32_t line, std::string_view name) -> const type_info& {
        const auto found = program.facts().type_of(program.node(line, name, node_kind::local), pattern_context);
        REQUIRE(found.has_value());
        return program.facts().type(*found);
    };
    auto line = std::uint32_t{15};
    for (const auto* owner : {"a", "b", "c", "d", "e"}) {
        INFO(owner);
        CHECK(type(line, owner).inferred == gsl_category::owner);
        CHECK_FALSE(type(line++, owner).refers);
    }
    for (const auto* view : {"f", "g", "h", "i", "j"}) {
        INFO(view);
        CHECK(type(line++, view).refers);
    }
    CHECK_FALSE(type(line++, "k").refers);
    CHECK_FALSE(type(line, "l").refers);
    CHECK(type(20, "f").inferred == gsl_category::pointer);
    CHECK(type(23, "i").inferred == gsl_category::pointer);
}

TEST_CASE("a call knows the lifetimebound parameters and constructor it resolves to", "[binder]") {
    const auto program = bound{
        "auto first(const std::string& s [[clang::lifetimebound]], int n) -> std::string_view { return s; }\n"
        "main: () = {\n"
        "    s: std::string = \"a\";\n"
        "    v: std::string_view = first(s, 1);\n"
        "    w: std::string_view = (s.data(), 1u);\n"
        "    std::cout << v << w;\n"
        "}\n"};
    const auto call = program.facts().callee(program.node(4, "first(", node_kind::call), pattern_context);
    REQUIRE(call.has_value());
    REQUIRE(call->parameters.size() == 2);
    CHECK(call->parameters[0].lifetimebound);
    CHECK_FALSE(call->parameters[1].lifetimebound);
    CHECK_FALSE(call->constructor);
    const auto local = program.facts().callee(program.node(5, "w", node_kind::local), pattern_context);
    REQUIRE(local.has_value());
    CHECK(local->constructor);
}

TEST_CASE("a call of an instantiation names the context its body is bound in", "[binder]") {
    const auto program = bound{
        "show: <T> (v: T) -> T = v;\n"
        "main: () = { std::cout << show(1) << show(2.0); }\n"};
    const auto function = program.declaration(1);
    const auto integer = program.context_named(function, "show<int>");
    REQUIRE(integer.has_value());
    const auto callee = program.facts().callee(program.node(2, "show(1)", node_kind::call), pattern_context);
    REQUIRE(callee.has_value());
    CHECK(callee->context == *integer);
    CHECK(callee->cpp2_declaration == function);
}

TEST_CASE("a data member is a field, and its type's member functions are not", "[binder]") {
    const auto program = bound{
        "holder: type = {\n"
        "    s: std::string = \"a\";\n"
        "    size: (this) -> std::size_t = s.size();\n"
        "}\n"
        "main: () = { h: holder = (); std::cout << h.size(); }\n"};
    const auto member = program.facts().declaration(program.node(3, "s.", node_kind::name), pattern_context);
    REQUIRE(member.has_value());
    CHECK(program.facts().decl(*member).field);
    const auto callee = program.facts().callee(program.node(5, "h.size", node_kind::call), pattern_context);
    REQUIRE(callee.has_value());
    CHECK_FALSE(program.facts().decl(callee->function).field);
    CHECK(callee->context == pattern_context);
}

TEST_CASE("a UFCS call whose function a member hides binds to that function", "[binder]") {
    const auto program = bound{
        "lib: namespace = { item: type = { } scale: (i: item, k: int) -> int = k; }\n"
        "holder: type = {\n"
        "    scale: (this) -> int = 1;\n"
        "    use: (this, i: lib::item) -> int = i.scale(3) + scale();\n"
        "}\n"
        "main: () -> int = { h: holder = (); return h.use(lib::item()); }\n"};
    const auto call = program.node(4, "i.scale", node_kind::call);
    CHECK(program.facts().report(call).state == binding_state::bound);
    const auto callee = program.facts().callee(call, pattern_context);
    REQUIRE(callee.has_value());
    CHECK_FALSE(callee->member);
    CHECK(program.facts().decl(callee->function).qualified_name == "lib::scale");
    REQUIRE(callee->cpp2_declaration.has_value());
    CHECK(callee->cpp2_declaration->span.begin == source_position{1, 37});
}

TEST_CASE("generated members and inspect bindings are declared by their own source nodes", "[binder]") {
    const auto program = bound{
        "color: @enum type = { red; green; }\n"
        "u: @union type = {\n"
        "    i: int;\n"
        "}\n"
        "main: () = {\n"
        "    c := color::green;\n"
        "    x: u = ();\n"
        "    x.set_i(1);\n"
        "    v: std::variant<int, double> = 3;\n"
        "    _ = inspect v -> int { is int as n = n + 1; is _ = 0; };\n"
        "    _ = c;\n"
        "    _ = x;\n"
        "}\n"};
    const auto declared = [&](const cpp2_ref& name) -> std::optional<cpp2_ref> {
        const auto declaration = program.facts().declaration(name, pattern_context);
        REQUIRE(declaration.has_value());
        return program.facts().decl(*declaration).cpp2;
    };
    // An enumerator is where it is written.
    const auto green = declared(program.node(6, "green", node_kind::name));
    REQUIRE(green.has_value());
    CHECK(green->span.begin == source_position{1, 28});
    // An accessor is the alternative it accesses.
    const auto set = program.facts().callee(program.node(8, "x.set_i", node_kind::call), pattern_context);
    REQUIRE(set.has_value());
    REQUIRE(set->cpp2_declaration.has_value());
    CHECK(set->cpp2_declaration->span.begin == source_position{3, 5});
    // An inspect alternative's binding is its name.
    const auto n = declared(program.node(10, "n +", node_kind::name));
    REQUIRE(n.has_value());
    CHECK(n->span.begin == source_position{10, 38});
    CHECK(program.facts().report(program.node(10, "n =", node_kind::name)).state == binding_state::bound);
}

TEST_CASE("a const or pointer type binds whole", "[binder]") {
    const auto program = bound{
        "shape: @polymorphic_base type = { }\n"
        "circle: type = { this: shape; }\n"
        "area: (s: * const shape) -> int = {\n"
        "    return inspect s* -> int { is const circle = 1; is _ = 0; };\n"
        "}\n"
        "f: (p: * const int, copy q: const int) -> int = p* + q;\n"
        "main: () -> int = { c: circle = (); x: const int = 2; return area(c&) + f(x&, x); }\n"};
    const auto type = [&](std::uint32_t line, std::string_view text) -> const type_info& {
        const auto found = program.facts().type_of(program.node(line, text, node_kind::type), pattern_context);
        REQUIRE(found.has_value());
        return program.facts().type(*found);
    };
    const auto& pattern = type(4, "const circle");
    CHECK(pattern.is_const);
    REQUIRE(pattern.declaration.has_value());
    CHECK(program.facts().decl(*pattern.declaration).qualified_name == "circle");
    CHECK(type(6, "const int)").is_const);
    CHECK(type(6, "* const int").pointer);
    CHECK(type(3, "* const shape").cpp2 == "*const shape");
    // The name inside keeps its unqualified type.
    CHECK(program.type_name(program.node(4, "circle", node_kind::name)) == "circle");
}

TEST_CASE("an included header's nodes bind in the header's file", "[binder][headers]") {
    const auto root = test_support::scratch_dir("cppfrontier-binder-header");
    const auto header_source = std::string{"twice: (x: int) -> int = x + x;\n"};
    test_support::write_file(root / "h.h2", header_source);
    auto options = translation_options{};
    options.source_path = (root / "main.cpp2").string();
    const auto main = translator{}.translate_source("#include \"h.h2\"\nmain: () -> int = twice(2);\n", options);
    REQUIRE_FALSE(main.has_errors());
    REQUIRE(main.headers.size() == 1);
    options.source_path = main.headers[0];
    const auto header = translator{}.translate_source(header_source, options);
    REQUIRE_FALSE(header.has_errors());
    auto unit = main.lowered;
    auto& file = unit.headers.emplace_back(header.lowered.main);
    file.path = (root / "h.h").string();
    for (auto& range : file.map) range.node.file = 1;
    const auto bound = bind_translation(session(), unit, (root / "main.cpp").string(), {{file.path, header.cpp1}});
    REQUIRE(bound.facts != nullptr);
    REQUIRE(bound.unit.error_count() == 0);
    const auto& facts = *bound.facts;
    const auto find = [&](std::uint32_t file_index, source_position at, node_kind kind) {
        for (const auto& node : facts.nodes()) {
            if (node.file == file_index && node.span.begin == at && node.kind == kind) return node;
        }
        FAIL("no node at " << at.line << ":" << at.column << " in file " << file_index);
        return cpp2_ref{};
    };
    // The call in the main file is of the header's function.
    const auto callee = facts.callee(find(0, {2, 19}, node_kind::call), pattern_context);
    REQUIRE(callee.has_value());
    REQUIRE(callee->cpp2_declaration.has_value());
    CHECK(callee->cpp2_declaration->file == 1);
    CHECK(callee->cpp2_declaration->span.begin == source_position{1, 1});
    // A name in the header refers to the header's parameter.
    const auto declaration = facts.declaration(find(1, {1, 26}, node_kind::name), pattern_context);
    REQUIRE(declaration.has_value());
    const auto& parameter = facts.decl(*declaration).cpp2;
    REQUIRE(parameter.has_value());
    CHECK(parameter->file == 1);
    CHECK(parameter->span.begin == source_position{1, 9});
    // Read as the header's own, its nodes are in file 0 and the main file's declarations are none.
    const auto own = file_facts{facts, 1};
    CHECK(own.decl(*declaration).cpp2->file == 0);
    const auto from_main = file_facts{facts, 0}.callee(find(0, {2, 19}, node_kind::call), pattern_context);
    REQUIRE(from_main.has_value());
    CHECK_FALSE(from_main->cpp2_declaration.has_value());
}
