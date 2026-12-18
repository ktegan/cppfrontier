#include <catch2/catch_all.hpp>
#include <cppfrontier/cpp1_model.hpp>
#include <cppfrontier/source.hpp>

#include <algorithm>
#include <cstdint>
#include <set>
#include <string>
#include <string_view>
#include <vector>

namespace {

using cppfrontier::cpp1_model;
using kind = cpp1_model::declaration_kind;

auto model_of(std::string text) -> cpp1_model {
    return cppfrontier::read_cpp1_model(cppfrontier::source_text::from_bytes(std::move(text)));
}

auto find(const cpp1_model& model, std::string_view name) -> const cpp1_model::declaration* {
    const auto found = std::ranges::find(model.declarations, name, &cpp1_model::declaration::name);
    return found == model.declarations.end() ? nullptr : &*found;
}

}

TEST_CASE("the Cpp1 model reads the declarations of Cpp1 lines by their words", "[cpp1][model]") {
    const auto model = model_of(
        "struct Point { int x; int f(); };\n"
        "enum class Color { red };\n"
        "using Alias = int;\n"
        "typedef void (*Callback)(int);\n"
        "template<class T> concept Small = sizeof(T) < 4;\n"
        "namespace lib::detail { constexpr int base = 30; }\n"
        "namespace short_name = lib;\n"
        "using lib::detail::base;\n"
        "[[noreturn]] void fail(const char*);\n"
        "std::vector<int> values(int n) { return {}; }\n"
        "int counter{0};\n"
        "template<class T> struct box { box(T); };\n"
        "template<class T> box(T) -> box<T>;\n"
        "main: () = { }\n");
    const auto expect = [&](std::string_view name, kind value, bool at_namespace_scope,
                            std::string_view space) {
        INFO(name);
        const auto* found = find(model, name);
        REQUIRE(found != nullptr);
        CHECK(found->kind == value);
        CHECK(found->at_namespace_scope == at_namespace_scope);
        CHECK(found->space == space);
    };
    expect("Point", kind::type, true, "");
    expect("Color", kind::type, true, "");
    expect("Alias", kind::alias, true, "");
    expect("Callback", kind::alias, true, "");
    expect("Small", kind::concept_declaration, true, "");
    expect("lib", kind::namespace_node, true, "");
    expect("detail", kind::namespace_node, true, "lib");
    expect("base", kind::object, true, "lib::detail");
    expect("short_name", kind::namespace_node, true, "");
    expect("fail", kind::function, true, "");
    expect("values", kind::function, true, "");
    expect("counter", kind::object, true, "");
    expect("box", kind::type, true, "");
    CHECK(find(model, "x") == nullptr);
    CHECK(find(model, "f") == nullptr);
    CHECK(find(model, "T") == nullptr);
    CHECK(model.no_return_functions.contains("fail"));
    CHECK(model.deduction_guides.contains("box"));
    CHECK(model.declarations.back().line == 12);
}

TEST_CASE("the Cpp1 model reads explicit guides and noreturn attributes of any spelling",
          "[cpp1][model][hunt]") {
    const auto model = model_of(
        "#define NORET [[noreturn]]\n"
        "#define INDIRECT NORET\n"
        "#define NORET_IF(x) __attribute__((noreturn))\n"
        "NORET void a();\n"
        "INDIRECT inline void b();\n"
        "NORET_IF(1) void c(int);\n"
        "__attribute__((noreturn)) void d();\n"
        "[[gnu::noreturn]] void e();\n"
        "void f(int noreturn);\n"
        "template<class T> explicit box(T) -> box<T>;\n"
        "template<class T> explicit(true) crate(T) -> crate<T>;\n"
        "main: () = { }\n");
    CHECK(model.no_return_functions == std::set<std::string, std::less<>>{"a", "b", "c", "d", "e"});
    CHECK(model.deduction_guides == std::set<std::string, std::less<>>{"box", "crate"});
}

TEST_CASE("the Cpp1 model reads every declarator, also after a class or typedef body",
          "[cpp1][model][hunt]") {
    const auto model = model_of(
        "typedef struct { int v; } Foo;\n"
        "typedef struct Tag { void (*cb)(int); } Bar, *BarPtr;\n"
        "struct S { struct In { int i; } in; } s1, *s2, s3[2] = {};\n"
        "int a = 1, b[2] = {1, 2}, *c;\n"
        "typedef void (*Cb)(int), Fn(int);\n"
        "struct alignas(8) Al { int x; } al;\n"
        "struct S* make() { int local = 0; return nullptr; }\n"
        "main: () = { }\n");
    auto names = std::vector<std::pair<std::string, kind>>{};
    for (const auto& declaration : model.declarations) {
        if (declaration.at_namespace_scope) names.emplace_back(declaration.name, declaration.kind);
    }
    CHECK(names == std::vector<std::pair<std::string, kind>>{
        {"Foo", kind::type}, {"Tag", kind::type}, {"Bar", kind::type}, {"BarPtr", kind::alias},
        {"S", kind::type}, {"s1", kind::object}, {"s2", kind::object}, {"s3", kind::object},
        {"a", kind::object}, {"b", kind::object}, {"c", kind::object}, {"Cb", kind::alias},
        {"Fn", kind::alias}, {"Al", kind::type}, {"al", kind::object}, {"S", kind::type}});
}

TEST_CASE("the Cpp1 model marks alias templates", "[cpp1][model][hunt]") {
    const auto model = model_of(
        "using P = const int*;\n"
        "template<class T> using TP = T*;\n"
        "main: () = { }\n");
    REQUIRE(find(model, "P") != nullptr);
    REQUIRE(find(model, "TP") != nullptr);
    CHECK(!find(model, "P")->alias_template);
    CHECK(find(model, "TP")->alias_template);
}

TEST_CASE("the Cpp1 model reads the member functions of a class",
          "[cpp1][model][hunt]") {
    const auto model = model_of(
        "struct person { std::string n;\n"
        "  std::string_view name() const { return n; }\n"
        "  [[nodiscard]] virtual const char* text() const;\n"
        "  public: static auto make() -> person; explicit person(int);\n"
        "  person& operator=(const person&); bool operator==(const person&) const;\n"
        "  std::string_view operator[](int) const;\n"
        "  operator int() const; ~person(); void (*f)(int);\n"
        "  template <typename T> T* as(); friend int g(person);\n"
        "  void add(const int& a, std::string& s) { } };\n"
        "main: () = { }\n");
    const auto* found = find(model, "person");
    REQUIRE(found != nullptr);
    using function = cpp1_model::declaration::member_function;
    CHECK(found->functions == std::vector<function>{
        {"name", {}}, {"text", {}}, {"make", {}}, {"person", {}}, {"operator=", {}},
        {"operator==", {}}, {"operator[]", {}}, {"add", {1}}});
}

TEST_CASE("the Cpp1 model reads parenthesized declarators and unscoped enumerators",
          "[cpp1][model][hunt]") {
    const auto model = model_of(
        "#define WRAP(x) x\n"
        "int (*fp)(int) = nullptr, arr[3];\n"
        "int (&ref)[3] = arr;\n"
        "void (*handler(int))(int);\n"
        "WRAP(*wrapped);\n"
        "enum E : int { A, B = 2, C = (1 << 2), };\n"
        "typedef enum { D } F;\n"
        "enum class G { H };\n"
        "namespace n { enum { I }; }\n"
        "struct S { enum { J }; };\n"
        "main: () = { }\n");
    auto names = std::vector<std::pair<std::string, kind>>{};
    for (const auto& declaration : model.declarations) {
        if (declaration.at_namespace_scope) names.emplace_back(declaration.name, declaration.kind);
    }
    CHECK(names == std::vector<std::pair<std::string, kind>>{
        {"fp", kind::object}, {"arr", kind::object}, {"ref", kind::object},
        {"handler", kind::function}, {"E", kind::type}, {"A", kind::object},
        {"B", kind::object}, {"C", kind::object}, {"D", kind::object}, {"F", kind::alias},
        {"G", kind::type}, {"n", kind::namespace_node}, {"I", kind::object}, {"S", kind::type}});
}

TEST_CASE("the Cpp1 model reads the non-const lvalue reference parameters of a function",
          "[cpp1][model][hunt]") {
    const auto model = model_of(
        "void add(std::vector<std::string_view>& v, const std::string& s);\n"
        "template<class T> void put(T &v, std::string const& s, int n = f(1, 2), T&& w);\n"
        "inline auto swap_in(const char*& p, char* const& q, std::map<int, int&> m) -> void;\n"
        "int look(const std::vector<int>& v, int (*f)(int&));\n"
        "main: () = { }\n");
    const auto at = [&](std::string_view name) {
        const auto* found = find(model, name);
        REQUIRE(found != nullptr);
        return found->writable;
    };
    using indices = std::vector<std::size_t>;
    CHECK(at("add") == indices{0});
    CHECK(at("put") == indices{0});
    CHECK(at("swap_in") == indices{0});
    CHECK(at("look").empty());
}

TEST_CASE("the Cpp1 model reads words outside comments and literals", "[cpp1][model]") {
    const auto model = model_of(
        "#define TWICE(x) ((x) + (x)) // twice\n"
        "#define NAME(n) n##_t\n"
        "int a = TWICE(b); /* comment */ const char* s = \"text\";\n"
        "NAME(c) d;\n"
        "#include <vector>\n"
        "using namespace std::literals;\n"
        "main: () = { }\n");
    CHECK(model.words.at("TWICE") == std::vector<std::uint32_t>{1, 3});
    CHECK(model.words.at("x") == std::vector<std::uint32_t>{1, 3});
    CHECK_FALSE(model.holds("twice"));
    CHECK_FALSE(model.holds("comment"));
    CHECK_FALSE(model.holds("text"));
    REQUIRE(model.lines.size() == 6);
    CHECK_FALSE(model.lines[2].opaque);
    CHECK(model.lines[3].opaque);
    CHECK(model.lines[4].opaque);
    CHECK(model.macros.at("NAME").pastes);
    CHECK(model.macro_lines.at(1) == "TWICE");
    CHECK(model.macro_lines.at(5).empty());
    REQUIRE(model.using_directives.size() == 1);
    CHECK(model.using_directives[0].target == "std::literals");
    CHECK(model.using_directives[0].line == 6);
    CHECK(model.using_directives[0].space.empty());
}

TEST_CASE("the Cpp1 model reads each branch of an #if from the braces open at the #if",
          "[cpp1][model]") {
    const auto model = model_of(
        "#if A\n"
        "struct S {\n"
        "#else\n"
        "struct S : base {\n"
        "#endif\n"
        "    int member;\n"
        "};\n"
        "int after;\n"
        "main: () = { }\n");
    CHECK(find(model, "member") == nullptr);
    const auto* after = find(model, "after");
    REQUIRE(after != nullptr);
    CHECK(after->at_namespace_scope);
}

TEST_CASE("the Cpp1 model reads the free operator functions a line's operator tokens may call",
          "[cpp1][model][hunt]") {
    const auto model = model_of(
        "inline V twice(V v) { return v + v; }\n"
        "inline bool differ(V a, V b) { return a != b && a < b; }\n"
        "const char* s = \"a + b\"; // c - d\n");
    const auto lines = [&](std::string_view name) {
        const auto found = model.operator_uses.find(name);
        return found == model.operator_uses.end() ? std::vector<std::uint32_t>{} : found->second;
    };
    CHECK(lines("operator+") == std::vector<std::uint32_t>{1});
    CHECK(lines("operator!=") == std::vector<std::uint32_t>{2});
    CHECK(lines("operator==") == std::vector<std::uint32_t>{2});
    CHECK(lines("operator<=>") == std::vector<std::uint32_t>{2});
    CHECK(lines("operator&&") == std::vector<std::uint32_t>{2});
    CHECK(lines("operator*") == std::vector<std::uint32_t>{3});
    CHECK(lines("operator-").empty());
    CHECK_FALSE(model.operator_uses.contains("operator="));
}
