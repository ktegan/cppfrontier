#pragma once

#include <cppfrontier/source.hpp>

#include <cstdint>
#include <map>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace cppfrontier {

// What the Cpp1 lines, directives and imports of a source file declare and
// use, read once by `read_cpp1_model`. Cpp1 is read at word level, not
// parsed: a name is declared where the words around it have the form of a
// declaration, and a line uses each of its identifiers.
struct cpp1_model final {
    // A Cpp1 line, directive or import.
    struct line final {
        std::uint32_t number = 0;
        source_category category = source_category::cpp1;
        // The name of a directive, as `define` or `include`, else empty.
        std::string directive;
        // A Cpp1 line that begins inside Cpp1 braces, parentheses or brackets.
        bool nested = false;
        // A Cpp1 line, `#include`, `#define` or `#undef` after which no Cpp1 statement, braces,
        // parentheses or brackets are open.
        bool closes_statements = false;
        // An `#include` or import, or a Cpp1 line that names a macro that
        // pastes tokens: it may declare any name.
        bool opaque = false;
        // Its words, in order, without those of the macros it names.
        std::vector<std::string> words;
    };

    enum class declaration_kind : std::uint8_t {
        // `struct X`, `class X`, `union X`, `enum X`, `enum class X`, and
        // `typedef struct { ... } X;`.
        type,
        // `using X = ...;` or `typedef ... X;`.
        alias,
        concept_declaration,
        namespace_node,
        // `using a::X;`.
        using_name,
        // `T f(...)` at namespace scope.
        function,
        // `T x;`, `T x = ...;`, `T x{...};` or `T x[n];` at namespace scope.
        object,
    };

    struct declaration final {
        std::string name;
        declaration_kind kind = declaration_kind::type;
        std::uint32_t line = 0;
        // Declared directly in the file or a Cpp1 namespace, not in a class,
        // function or other braces.
        bool at_namespace_scope = false;
        // The Cpp1 namespaces that enclose a declaration at namespace scope,
        // as `a::b`, empty at file scope.
        std::string space;
        // An alias template, `template <class T> using V = std::vector<T>;`.
        bool alias_template = false;
        // A type declared `enum X` or `enum class X`.
        bool enumeration = false;
        // Declared on a Cpp1 line of a `.h2` header that the file includes;
        // `line` is that `#include` line.
        bool included = false;
        // The indices of a function's parameters that are non-const lvalue
        // references, `0` of `void add(std::vector<int>& v, const T& x)`.
        std::vector<std::size_t> writable;
        // A member function of a class, `void add(int& x);`.
        struct member_function final {
            std::string name;
            // As for a function.
            std::vector<std::size_t> writable;
            auto operator==(const member_function&) const -> bool = default;
        };
        // The member functions of a class.
        std::vector<member_function> functions;
    };

    struct macro final {
        // The words and operator function names of its definitions; one name
        // may be defined more than once.
        std::vector<std::string> words;
        std::vector<std::string> operators;
        // A definition pastes tokens, `n##_t`.
        bool pastes = false;
    };

    // A Cpp1 `using namespace n;`, or a using-declaration `using a::X;`.
    struct using_directive final {
        std::uint32_t line = 0;
        // The namespace, or what a using-declaration names, as written,
        // without whitespace other than between words, `enum E`.
        std::string target;
        // As for a declaration.
        bool at_namespace_scope = false;
        std::string space;
        // Which namespaces of `space` are inline, and the namespace whose
        // lookup it changes: the innermost one of `space` that is not inline.
        std::vector<bool> inline_parts;
        std::string scope;
    };

    // In source order.
    std::vector<line> lines;
    // Each word of the lines, with the lines that hold it in order. A line
    // that names a macro holds the words of its definitions too, through the
    // macros those name.
    std::map<std::string, std::vector<std::uint32_t>, std::less<>> words;
    // Each operator function name a line may declare, `operator+` or
    // `operator""_km`, also through a macro it names, with the lines that
    // may declare it.
    std::map<std::string, std::vector<std::uint32_t>, std::less<>> operators;
    // Each free operator function a Cpp1 line's operator tokens may call,
    // `operator+` for `a + b`, with the lines that hold such a token.
    std::map<std::string, std::vector<std::uint32_t>, std::less<>> operator_uses;
    std::map<std::string, macro, std::less<>> macros;
    // The `#define`, `#undef` and `#include` lines, with the name of the macro
    // each defines or undefines, empty for an `#include`.
    std::map<std::uint32_t, std::string> macro_lines;
    // In source order.
    std::vector<declaration> declarations;
    std::vector<using_directive> using_directives;
    std::vector<using_directive> using_declarations;
    // The class templates a Cpp1 line declares a deduction guide for,
    // `box(T) -> box<T>;`.
    std::set<std::string, std::less<>> deduction_guides;
    // The unqualified names of the functions declared `[[noreturn]]`.
    std::set<std::string, std::less<>> no_return_functions;
    // The conditional branches and `#pragma` push regions.
    directive_regions regions;
    // The `#pragma` lines that enter or leave no region, and the Cpp1 lines
    // that apply one by `_Pragma` or `__pragma`, also through a macro.
    std::vector<std::uint32_t> pragmas;

    // Whether a line holds `word`.
    [[nodiscard]] auto holds(std::string_view word) const -> bool { return words.contains(word); }
    // The line numbered `number`, or null when it is no Cpp1 line, directive or import.
    [[nodiscard]] auto line_at(std::uint32_t number) const -> const line*;
};

[[nodiscard]] auto read_cpp1_model(const source_text& source) -> cpp1_model;

}
