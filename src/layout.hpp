#pragma once

#include <cppfrontier/cpp1_model.hpp>
#include <cppfrontier/ir.hpp>
#include <cppfrontier/source.hpp>
#include <cppfrontier/token.hpp>

#include <algorithm>
#include <cstdint>
#include <functional>
#include <map>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "chain.hpp"
#include "declaration_bindings.hpp"
#include "declaration_order.hpp"
#include "ir_walk.hpp"
#include "lowering.hpp"
#include "operator_calls.hpp"
#include "scope_model.hpp"

// The analyses that decide where each declaration of a program is emitted
// and in which forms, for the emitter (emitter.cpp).

namespace cppfrontier {

// A source position as a (line, column) pair, which orders positions.
using source_order = std::pair<std::uint32_t, std::uint32_t>;

[[nodiscard]] inline auto line_column(source_position value) -> source_order {
    return {value.line, value.column};
}

[[nodiscard]] inline auto is_namespace(const ir_declaration& declaration) -> bool {
    return declaration.kind == declaration_kind::namespace_node && declaration.alias.empty();
}

[[nodiscard]] inline auto is_type(const ir_declaration& declaration) -> bool {
    return declaration.kind == declaration_kind::type && declaration.alias.empty();
}

// Concepts are emitted with the type declarations, which may use them as
// template parameter constraints.
[[nodiscard]] inline auto is_concept(const ir_declaration& declaration) -> bool {
    return declaration.kind == declaration_kind::concept_declaration;
}


// Whether `declaration`, or a member of it through namespaces, satisfies `predicate`.
[[nodiscard]] inline auto namespace_contains(const ir_declaration& declaration,
                                             const auto& predicate) -> bool {
    if (predicate(declaration)) return true;
    if (!is_namespace(declaration)) return false;
    return std::ranges::any_of(declaration.members, [&](const auto& member) {
        return namespace_contains(member, predicate);
    });
}

// The line number of the source line at `index`.
[[nodiscard]] inline auto line_number_at(std::size_t index) -> std::uint32_t {
    return static_cast<std::uint32_t>(index + 1);
}

// The conditional regions that enclose each source line, outermost first, and
// those that enclose every declaration, as a header guard does.
class region_chains final {
public:
    // `top_index` is the index of the first line after the leading lines.
    region_chains(const directive_regions& regions, std::size_t top_index)
        : regions_{regions},
          ambient_{top_index < regions.line_chains.size()
                       ? regions.chains[regions.line_chains[top_index]] : regions.chains.front()} {}

    // The regions that enclose every declaration.
    [[nodiscard]] auto ambient() const -> const std::vector<std::size_t>& { return ambient_; }
    // The regions that enclose source line `line`.
    [[nodiscard]] auto chain_at(std::uint32_t line) const -> const std::vector<std::size_t>& {
        if (line == 0 || line > regions_.line_chains.size()) return ambient_;
        return regions_.chains[regions_.line_chains[line - 1]];
    }

private:
    const directive_regions& regions_;
    const std::vector<std::size_t>& ambient_;
};

// Names that Cpp1 lines declare as types, aliases, namespaces or concepts, or
// bring in with a using-declaration, at any depth.
[[nodiscard]] auto cpp1_declared_names(const cpp1_model& cpp1) -> std::set<std::string>;

// The operator functions a declaration may call: those its calls of known
// operand types may call, and the names of its calls that may call any
// function of their name (`operator_functions::calls_any`).
struct operator_callees final {
    std::vector<const ir_declaration*> functions;
    std::set<std::string> any_named;
};

// The tokens of a program's source by position, and what the source of a
// declaration names and which operator functions it may call.
class declaration_scan final {
public:
    declaration_scan(const ir_program& program, const scope_model& scopes,
                     const token_list& tokens);
    declaration_scan(const declaration_scan&) = delete;
    auto operator=(const declaration_scan&) -> declaration_scan& = delete;

    // The identifier tokens by position, for the names in a declaration's text.
    [[nodiscard]] auto identifiers() const -> const std::vector<const token*>& { return identifiers_; }
    // The tokens by position.
    [[nodiscard]] auto source_tokens() const -> const std::vector<const token*>& {
        return source_tokens_;
    }
    [[nodiscard]] auto operators() const -> const operator_functions& { return operators_; }
    [[nodiscard]] auto overloads() const -> const call_overloads& { return overloads_; }
    // The end of the source text of `declaration`. A generated declaration's
    // span runs from its origin to the end of that line, whose source tokens
    // are not its text.
    [[nodiscard]] auto end_of(const ir_declaration& declaration) const -> source_order;
    // The source tokens of `declaration`, or of its part `within`.
    [[nodiscard]] auto tokens_of(const ir_declaration& declaration,
                                 std::optional<source_span> within = std::nullopt) const
        -> std::span<const token* const>;
    // The names of the operator functions that the source of `declaration`
    // may call (`operator_calls`).
    [[nodiscard]] auto called_operators(const ir_declaration& declaration) const
        -> std::set<std::string>;
    // The operator functions other than itself that the source of
    // `declaration` may call, or its part `within`, and in `certain` those
    // that a call of known operand types calls as its only candidate.
    [[nodiscard]] auto operator_targets(
        const ir_declaration& declaration, std::optional<source_span> within = std::nullopt,
        std::unordered_set<const ir_declaration*>* certain = nullptr) const
        -> operator_callees;
private:
    const scope_model& scopes_;
    std::vector<const token*> identifiers_;
    std::vector<const token*> source_tokens_;
    operator_functions operators_;
    call_overloads overloads_;
};

// The Cpp1 lines and directives of a program's source around its
// declarations: what they may declare, include or change for a declaration
// that moves past them.
class cpp1_neighbors final {
public:
    cpp1_neighbors(const cpp1_model& cpp1, const source_text& source, const scope_model& scopes,
                   const declaration_bindings& bindings, const declaration_scan& scan,
                   const ir_program& program, std::uint32_t first_line);
    cpp1_neighbors(const cpp1_neighbors&) = delete;
    auto operator=(const cpp1_neighbors&) -> cpp1_neighbors& = delete;

    // The words of the lines after the leading lines, with the lines that hold
    // them, in order.
    [[nodiscard]] auto words() const
        -> const std::map<std::string, std::vector<std::uint32_t>, std::less<>>& {
        return words_;
    }
    // The lines after the leading lines that may declare any name: `#include`
    // and import lines.
    [[nodiscard]] auto include_lines() const -> const std::vector<std::uint32_t>& {
        return include_lines_;
    }
    // The Cpp1 lines after the leading lines.
    [[nodiscard]] auto lines() const -> const std::vector<std::uint32_t>& { return lines_; }
    // Each operator function name with the last line after the leading lines
    // that may declare it.
    [[nodiscard]] auto operator_lines() const
        -> const std::map<std::string, std::uint32_t, std::less<>>& {
        return operator_lines_;
    }
    // The names that Cpp2 declares, and `cpp2`.
    [[nodiscard]] auto cpp2_names() const -> const std::set<std::string, std::less<>>& { return cpp2_names_; }
    // The lines that define or undefine each macro.
    [[nodiscard]] auto macro_changes() const
        -> const std::map<std::string_view, std::vector<std::uint32_t>, std::less<>>& {
        return macro_changes_;
    }
    // Adds to `names` the words of the definitions of the macros it holds,
    // through the macros those name, as a declaration naming a macro names them.
    auto add_macro_words(std::set<std::string>& names) const -> void;
    // Whether the using-directive `directive` names, by a part of its
    // namespace's name, what a Cpp1 line may declare: a name not bound to a
    // Cpp2 declaration that a Cpp1 line holds, one after an `#include` or
    // import, or a namespace of a header included after the leading lines,
    // or a `std` namespace that an `#include` after it may declare
    // (`std_include_before_use`, a function's body counted as emitted with
    // the definitions).
    [[nodiscard]] auto directive_names_cpp1(const ir_declaration& directive) const -> bool;
    // For a namespace alias, using-declaration or using-directive that names
    // a name qualified by `std` bound to no declaration, the last `#include`
    // or import after it and before its first use, which may declare that
    // name; 0 when there is none. A use of an alias or using-declaration is
    // a name that finds it, or a Cpp1 line that holds its name; a use of a
    // using-directive is a name bound to no declaration, other than one
    // qualified by `std`, or a Cpp1 line other than a directive. A use in the
    // body or value of a declaration that `apart` accepts, emitted with the
    // definitions after the Cpp1 lines, is no use before an `#include`.
    [[nodiscard]] auto std_include_before_use(
        const ir_declaration& declaration,
        const std::function<bool(const ir_declaration&)>& apart = {}) const -> std::uint32_t;
    // Whether a binding of `declaration` in a piece that `in_piece` accepts
    // names, by its first part, what a Cpp1 line may declare: a name not bound
    // to a Cpp2 declaration or parameter, after an `#include` or import, or
    // one a Cpp1 line before the declaration holds.
    [[nodiscard]] auto binds_cpp1(const ir_declaration& declaration, const auto& in_piece) const
        -> bool;
    // The regions that hold line `line`, outermost first.
    [[nodiscard]] auto chain_of(std::uint32_t line) const -> const std::vector<std::size_t>&;
    // Whether a declaration at line `to` may not move to line `from`, before
    // it: when a `#pragma` between them that `to` may be compiled with, such
    // as `pack`, could change how it is compiled, or when a `#define`,
    // `#undef` or `#include` could change the condition of a region that a
    // copy of its directives enters at `from`: one that holds `from` and not
    // `to`, from its opening to `from`, or one that holds `to` and not
    // `from`, from `from` to its opening, where the line it holds may be
    // compiled with it. A declaration moved out of regions is emitted in copies of their
    // directives, and the regions it is moved out of are left before it and
    // entered again after it by copies of theirs.
    [[nodiscard]] auto crosses_directive(std::uint32_t from, std::uint32_t to) const -> bool;
    // Whether a Cpp1 line or directive from line `from` to before `to` that
    // `to` may be compiled with may declare or include what `declaration`
    // names, by its bindings: a declaration of such a line that a name binds
    // to, or a name bound to no declaration (not a member after `.`) whose
    // first part is a word of such a line other than `std` and Cpp1
    // keywords, or, after an `#include` or import there, any such name, one
    // qualified by `std` included, whose first part Cpp2 does not declare.
    // A move `crosses_directive` blocks counts too. With
    // `signature_only`, for a function's declaration emitted apart from its
    // definition, only what it names outside its body counts.
    [[nodiscard]] auto cpp1_between(std::uint32_t from, std::uint32_t to,
                                    const ir_declaration& declaration,
                                    bool signature_only = false) const -> bool;
    // Whether `declaration` names, other than by its parameters, its locals
    // and members after `.`, a word that first appears in a Cpp1 line or
    // directive after it, which that line may declare, or a name not declared
    // in Cpp2 or by a Cpp1 type, alias, concept or object before it, before
    // an `#include` or import, or may call an operator function that such a
    // line may declare.
    [[nodiscard]] auto names_later_cpp1(const ir_declaration& declaration) const -> bool;
    // The last line after `line` that declares what `binding`, of a
    // declaration in the namespace `space` (`a::b`), names: by its first
    // part, a Cpp1 declaration at namespace scope in `space` or a namespace
    // enclosing it, or a macro, which no Cpp1 line before `line` holds; or
    // the `#include` line that declares the header's declaration it names,
    // also as a qualifier.
    // 0 when there is none.
    [[nodiscard]] auto later_declaration(const declaration_binding& binding, std::uint32_t line,
                                         std::string_view space) const -> std::uint32_t;
    // Whether a binding of `declaration` in the namespaces `path` names what a
    // later line declares, as `later_declaration`.
    [[nodiscard]] auto names_later_declaration(const ir_declaration& declaration,
        const std::vector<const ir_declaration*>& path) const -> bool;

private:
    [[nodiscard]] auto cpp1_lines_of(const declaration_binding& binding) const
        -> const std::vector<std::uint32_t>&;

    const cpp1_model& cpp1_;
    const source_text& source_;
    const scope_model& scopes_;
    const declaration_bindings& bindings_;
    const declaration_scan& scan_;
    std::uint32_t first_line_ = 0;
    std::map<std::string, std::vector<std::uint32_t>, std::less<>> words_;
    std::vector<std::uint32_t> include_lines_;
    // A use in the body or value of `user`.
    struct body_use final {
        std::uint32_t line = 0;
        const ir_declaration* user = nullptr;
    };
    // The first line outside bodies and values that uses each alias or
    // using-declaration, by symbol, and its uses in bodies and values in line
    // order; likewise of any using-directive (`std_include_before_use`).
    std::unordered_map<symbol_id, std::uint32_t> first_uses_;
    std::unordered_map<symbol_id, std::vector<body_use>> body_uses_;
    std::uint32_t first_unbound_use_ = 0;
    std::vector<body_use> unbound_body_uses_;
    std::vector<std::uint32_t> lines_;
    std::map<std::string, std::uint32_t, std::less<>> operator_lines_;
    std::set<std::string, std::less<>> cpp2_names_;
    std::map<std::string_view, std::vector<std::uint32_t>, std::less<>> macro_changes_;
    // The `#include` lines.
    std::vector<std::uint32_t> include_directives_;
    // The lines of the Cpp1 declarations of what a `cpp1` binding names, but
    // using-declarations in namespace braces, which are copied before their users.
    mutable std::map<const scope_model::entry*, std::vector<std::uint32_t>> entry_lines_;
    // The lines of the file-scope Cpp1 declarations of each type, alias,
    // concept or object, which a later `#include` cannot declare again.
    std::map<std::string_view, std::vector<std::uint32_t>, std::less<>> closed_lines_;
    // The lines of the macros and of the Cpp1 declarations at namespace scope
    // of each name, with their namespaces, in order.
    std::map<std::string_view, std::vector<std::pair<std::uint32_t, std::string_view>>, std::less<>>
        later_declared_;
};

// Where the declarations of a program are emitted and in which forms: which
// using-directives are emitted early, which names each type needs complete,
// which functions are defined in place, and which types, members, aliases and
// constants are defined late, early or where they are declared.
class program_layout final {
public:
    // A Cpp1 using-directive or using-declaration: its line, its text and the
    // namespaces whose lookup it changes, outermost first.
    struct cpp1_directive final {
        std::uint32_t line = 0;
        std::string text;
        std::vector<std::string> scope;
        bool declares = false;
    };

    program_layout(const ir_program& input, const cpp1_model& cpp1,
                   const scope_model& scopes, const declaration_bindings& bindings,
                   const declaration_scan& scan, const cpp1_neighbors& neighbors,
                   program_aliases& aliases, const lowering_context& context,
                   std::string_view returns_space);
    program_layout(const program_layout&) = delete;
    auto operator=(const program_layout&) -> program_layout& = delete;

    // The innermost namespaces that using-directives, or namespace aliases, name.
    std::set<std::string> directive_namespaces;
    // The Cpp1 using-directives at namespace scope, and the using-declarations
    // in namespace braces, by line.
    std::vector<cpp1_directive> cpp1_directive_lines;
    // A namespace-scope using-directive is emitted before every declaration, so
    // that each in its namespace finds the names it makes visible, unless it
    // names a namespace alias of a namespace not declared in Cpp2, or what a
    // Cpp1 line after the leading lines, before or after it, may declare; then
    // it stays in place, or follows a later such line.
    std::set<const ir_declaration*> early_directives;
    // The namespace, as `::N::_`, that an early directive naming a namespace
    // alias names through it.
    std::map<const ir_declaration*, std::string> early_directive_targets;
    // What a binding names that the order of declarations depends on.
    enum class bound : std::uint8_t {
        other,
        cpp1,        // a type, alias or concept a Cpp1 line declares, or may (a
                     // `maybe_cpp1` or unresolved name with a part Cpp1 lines declare)
        using_name,  // a declaration through a using-declaration or namespace alias
        object,      // a namespace object
        function,    // a namespace function
        type,        // a Cpp2 type or concept
    };
    [[nodiscard]] auto bound_to(const declaration_binding& binding) const -> bound;
    // The declaration of `symbol`; null if none.
    [[nodiscard]] auto declaration_of(symbol_id symbol) const -> const ir_declaration*;
    // A nested type of a namespace-scope type that holds whole a type outside
    // it that needs it complete, as one deriving from it, or such a nested
    // type, is declared in it and defined after that outside type, unless, in
    // a namespace, that outside type is not in the same block.
    std::set<const ir_declaration*> nested_types_defined_late;
    // The namespace-scope types whose data members, bases or template heads,
    // at any depth of nesting, need a declaration defined late defined, or
    // such a type complete: each is defined with the definitions, after it.
    std::set<const ir_declaration*> types_defined_late;
    // A namespace-scope constexpr function that names nothing declared later,
    // such as a type declared after it, and no function but such a constexpr
    // function before it, is first declared and defined where it appears, so
    // Cpp1 code after it, such as a `static_assert`, and constants can
    // evaluate it, as is one whose result type is deduced and that a later
    // Cpp1 line, object type, data member or type alias names, so that it can
    // call it. The others are declared there and defined with the other
    // functions.
    [[nodiscard]] auto is_defined_in_place(const ir_declaration& declaration) const -> bool;
    // Likewise a constexpr member function that names nothing declared later is
    // defined in its type. Its body sees the types in its outermost enclosing
    // type complete, but those defined after their enclosing type, and the
    // types declared before that type that do not need it complete, directly
    // or through others. A member whose result type is deduced cannot be
    // called in its outermost type before its definition, so one naming a
    // later such member, or one defined late, is defined late too.
    std::set<const ir_declaration*> members_defined_late;
    // A member function whose result type is deduced and that a Cpp1 line,
    // object type, data member or type alias names is likewise defined in its
    // type, so that it can call it.
    std::set<const ir_declaration*> deduced_members_in_class;
    // A member function in a type template nested in a type, whose requires
    // clause names a member of an enclosing type, is defined in its class,
    // whatever it names: out of line the clause, ahead of the class name,
    // cannot see that member, and a qualified copy is another constraint.
    std::set<const ir_declaration*> members_in_constrained_class;
    // An object alias of its own type is defined right after its outermost
    // type, so that a constant after that type can evaluate it, when the
    // type's constexpr functions are defined in it and the alias names, or
    // uses the operator token of, no function but a member and nothing
    // declared later but the types in that outermost type.
    std::set<const ir_declaration*> aliases_defined_early;
    // A namespace-scope constant that names what is defined after the types (a
    // constexpr member defined late, a type-scope constant defined after all
    // types, a constexpr function that names one, such a constant, or an
    // object first declared at its definition) is
    // defined with the definitions, after what it names, and a constexpr
    // member that names one is defined late, as are its outermost type's
    // constants. A name names what it binds to, and one bound to no
    // declaration of the program each declaration of its name; a constructor
    // is named by its type, and an operator function by its token.
    std::set<const ir_declaration*> constants_defined_late;
    // The namespace functions and objects first declared at their definitions,
    // after the late declarations they name.
    std::set<const ir_declaration*> declared_at_definition;
    // The type of each `operator=` member, which names it as a constructor.
    std::map<const ir_declaration*, const ir_declaration*> constructed_types;
    // `declaration` and the namespace-scope type aliases that name it,
    // through such aliases.
    [[nodiscard]] auto named_with_aliases(const ir_declaration& declaration) const
        -> std::vector<const ir_declaration*>;
    // The late type that holds each declaration, itself included, by symbol.
    std::unordered_map<symbol_id, const ir_declaration*> late_type_of;
    // The types and type aliases the type alias `alias` names that it holds
    // whole (`declaration_binding::held`) or qualifies a name by.
    [[nodiscard]] auto alias_held(const ir_declaration& alias) const
        -> std::vector<const scope_model::entry*>;

private:
    // Indexes the declarations by symbol and the names Cpp1 lines declare.
    auto find_names() -> void;
    // Decides which using-directives are emitted early.
    auto decide_directives() -> void;
    // Finds which names each type needs complete and the nested types defined late.
    auto find_complete_types() -> void;
    // Indexes the namespace-scope constants and functions by name and symbol.
    auto index_namespace_members() -> void;
    // Decides the types and members defined late.
    auto decide_late_types() -> void;
    // Decides the member aliases defined early.
    auto decide_early_aliases() -> void;
    // Decides the constants defined late and the declarations first declared at
    // their definitions.
    auto decide_late_constants() -> void;
    // Indexes the late types by name and by the symbols they hold.
    auto index_late_types() -> void;
    auto add_directive_namespace(std::string_view target) -> void;
    auto add_cpp1_directive(const cpp1_model::using_directive& directive, bool declares) -> void;
    // Collects the Cpp2 using-directives and namespace aliases.
    auto collect_directives(const ir_declaration& declaration) -> void;
    // Whether the constant `value` names a later constant or constexpr function
    // that a Cpp1 line or directive between them keeps after it, or a
    // constexpr function that names a later Cpp1 line's word, which is
    // defined with the other functions. A generated constant, such as an
    // enumerator, names what its value names.
    [[nodiscard]] auto names_kept_after(const ir_declaration& value) const -> bool;
    // Whether `binding` may name a namespace function or `==` constant that
    // `predicate` accepts: the one it binds to, or, bound to no declaration of
    // the program, any of the last part of its name. A qualifier names none.
    [[nodiscard]] auto may_name_in_namespace(const declaration_binding& binding,
                                             const auto& predicate) const -> bool;
    // Whether `binding` may name what `bound` accepts, given the entry it
    // binds to, or, bound to no declaration of the program, what `named`
    // accepts, given the last part of its name.
    [[nodiscard]] auto may_name(const declaration_binding& binding, const auto& bound,
                                const auto& named) const -> bool;
    // Declarations by symbol, functions by overload set (scope and name),
    // and all by name.
    struct declaration_set final {
        std::unordered_set<symbol_id> symbols;
        std::set<std::pair<std::size_t, std::string_view>> overloads;
        std::set<std::string_view> names;
        auto insert(const ir_declaration& value, const scope_model& scopes) -> void {
            if (value.kind == declaration_kind::function) {
                overloads.emplace(scopes.outside(value.symbol).scope, value.name);
            }
            else symbols.insert(value.symbol);
            names.insert(value.name);
        }
        // Whether it holds `target`, or an overload of it.
        [[nodiscard]] auto contains(const scope_model::entry& target) const -> bool {
            return target.kind == scope_model::entry_kind::function
                ? overloads.contains({target.scope, target.name}) : symbols.contains(target.symbol);
        }
    };
    // Whether a binding of `declaration` may name one of `declarations`.
    [[nodiscard]] auto names_one_of(const ir_declaration& declaration,
                                    const declaration_set& declarations) const -> bool;
    // Whether the type or concept `held` needs `type` or one of its nested
    // types complete, directly or through others. A path to it passes only
    // through components found no earlier than its own.
    [[nodiscard]] auto needs_complete(const ir_declaration& type, symbol_id held) const -> bool;
    // A constant, or a constexpr function defined in place, that names no Cpp2
    // type, using-declaration, namespace alias or Cpp1 type, and no function whose
    // result type is deduced at run time, and only such constants and
    // functions, none of them kept after it, is defined where it is
    // declared, after what it names; `target` is when each of its
    // declarations is. With `before`, it is also declared before `before`.
    [[nodiscard]] auto defined_before(const scope_model::entry& target,
                                      std::optional<source_order> before) const -> bool;
    // Whether `declaration` names, by its bindings, a type defined late or
    // needing another complete, a namespace object or function not defined
    // before it, a function whose result type is deduced at run time, what a
    // using-declaration or namespace alias names, a Cpp1 type, or a later
    // Cpp1 line's word (`complete` holds the types that are not late). A
    // type alias names the types it holds whole. A declaration a
    // metafunction generates names nothing late but such a word. With
    // `before`, the types each of whose declarations ends before it are not
    // late either, unless `before` is a type that they need complete, nor
    // are the constants defined before it, or, for a member of `before`,
    // before the first Cpp1 line or directive after it, which move ahead of
    // it. Nor is a name that only Cpp1 lines declare when every Cpp1 line or
    // directive holding it, and every `#include` or import, precedes the
    // declaration (or `before`).
    [[nodiscard]] auto names_late(const ir_declaration& declaration,
                                  const std::unordered_set<symbol_id>& complete = {},
                                  const ir_declaration* before = nullptr) const -> bool;
    // Whether `member` is a member function that may be defined in its type.
    [[nodiscard]] auto in_type(const ir_declaration& member) const -> bool;
    // Finds the members of `declaration` defined late or after their type.
    auto find_late_members(const ir_declaration& declaration,
                           const std::unordered_set<symbol_id>& complete,
                           const declaration_set& aliases_after,
                           const ir_declaration& outermost, bool templated,
                           std::vector<const ir_declaration*>& functions,
                           const enclosing_type* outer) -> void;
    // Makes late the `functions` that call a member defined late.
    auto find_late_calls(const std::vector<const ir_declaration*>& functions) -> void;
    // Finds the types defined late and their members defined late.
    auto find_types(const ir_declaration& declaration) -> void;
    // Finds the member aliases defined early.
    auto find_early_aliases(const ir_declaration& declaration) -> void;

    const ir_detail::emitted_declarations declarations_;
    const cpp1_model& cpp1_;
    const scope_model& scopes_;
    const declaration_bindings& bindings_;
    const declaration_scan& scan_;
    const cpp1_neighbors& neighbors_;
    program_aliases& aliases_;
    const lowering_context& context_;
    std::string_view returns_space_;
    // The Cpp2 namespace-scope using-directives.
    std::vector<const ir_declaration*> cpp2_directives_;
    // A function whose result type is deduced and that is not constexpr is
    // defined with the other functions, which is late for a call. Types named
    // in `complete` are not late.
    std::set<std::string> deduced_runtime_names_;
    // The declarations by symbol.
    std::unordered_map<symbol_id, const ir_declaration*> declaration_of_;
    // The graph of types and concepts whose edges lead from one to the types
    // and concepts whose bindings need it complete, as holding it whole,
    // deriving from it or qualifying a name with it in a template head, a
    // data member's initializer or a constant's value (`T` in `v: int ==
    // T::k;`), or that name it, a concept, in their template heads; and its
    // strongly connected components, each needing only those found before it.
    std::unordered_map<symbol_id, std::size_t> holder_ids_;
    std::vector<std::vector<std::size_t>> holder_edges_;
    dependency_components holder_components_;
    // The namespace-scope `==` constants and functions, by name and by symbol.
    std::multimap<std::string, const ir_declaration*, std::less<>> in_namespace_;
    std::unordered_map<symbol_id, const ir_declaration*> in_namespace_by_symbol_;
    // The names Cpp1 lines declare.
    std::set<std::string, std::less<>> cpp1_names_;
    // The results of `names_kept_after` and `defined_before` by declaration.
    mutable std::map<const ir_declaration*, bool> later_cpp1_functions_;
    mutable std::map<const ir_declaration*, bool> in_order_;
    // The last line of a declaration that names each function where Cpp1
    // checks it as it is declared, among the types: in an object's type, a
    // data member's initializer or a type alias. A function is named by its
    // overload set (scope and name), and by its name where a binding binds
    // to no declaration of the program.
    std::map<std::pair<std::size_t, std::string_view>, std::uint32_t> overload_lines_;
    std::map<std::string, std::uint32_t, std::less<>> unbound_name_lines_;
    // That line for `function`, or 0.
    [[nodiscard]] auto declaration_naming_line(const ir_declaration& function) const -> std::uint32_t;
    // A constexpr member function of a type that is not a template that names
    // an alias of its outermost type defined after that type, which GCC does
    // not let it read in the class, is defined after the alias, unless it is
    // defined late. One whose result type is deduced, which a later member
    // could not call, stays in the class. So is one whose result struct is
    // defined after that type defined after it.
    std::set<const ir_declaration*> members_after_type_;
    // The namespace-scope type aliases that name each declaration,
    // `V: type == V_t;` for `V_t`, which name it too.
    std::unordered_multimap<symbol_id, const ir_declaration*> aliases_of_;
};


// The type forward declarations come first, then (`defaults`) those types
// again with the template parameter defaults that name a Cpp2 type or object,
// which may be declared later, and the types whose template parameter types,
// constraints or `requires` clause name one, then the concepts, which may name those types, then
// (`late`) the forward declarations of types that a concept constrains, each
// in source order.
enum class type_stage : std::uint8_t { early, defaults, late };

// What the template heads of the types and the concepts name, which decides
// where a type is first declared and whether a concept is defined with the
// type declarations or in source order.
class type_heads final {
public:
    type_heads(const ir_program& program, const program_layout& layout,
               const cpp1_neighbors& neighbors, const declaration_bindings& bindings);
    type_heads(const type_heads&) = delete;
    auto operator=(const type_heads&) -> type_heads& = delete;

    // A concept that names what a Cpp1 line may declare, a function declared in
    // place after a using-directive, a using-declaration's name, a type that a
    // concept constrains, which is declared after the concepts, or such a
    // concept, is defined in source order.
    [[nodiscard]] auto is_late_concept(const ir_declaration& declaration) const -> bool {
        return late_concepts_.contains(declaration.symbol);
    }
    // Makes late the concepts `late` and those that name a late concept,
    // transitively.
    auto add_late_concepts(const std::vector<const ir_declaration*>& late) -> void;
    // Makes `type` first declared with its definition.
    auto add_head_named_late(const ir_declaration& type) -> void { heads_named_late_.insert(&type); }
    // Whether the signature of `declaration` names a concept.
    [[nodiscard]] auto is_constrained_type(const ir_declaration& declaration) const -> bool;
    // Whether the template head of `declaration` names a namespace object or
    // function, or what a Cpp1 line or using-declaration declares.
    [[nodiscard]] auto has_late_head(const ir_declaration& declaration) const -> bool;
    // A type whose template head or `requires` clause names a Cpp2 type, which
    // it may need complete, or what a Cpp1 line or a using-declaration may
    // declare, or whose template parameter defaults name that or a function
    // declared in place, after a using-directive, is first declared with its
    // definition. So is a type whose template head or `requires` clause calls
    // a UFCS function object, which the dependency graph orders, or names a
    // type alias or constant that is not defined early.
    [[nodiscard]] auto is_declared_at_definition(const ir_declaration& declaration) const -> bool;
    // Whether the template parameter defaults of `declaration` name a Cpp2
    // type, a namespace object or function, or what a Cpp1 line or
    // using-declaration declares.
    [[nodiscard]] auto has_late_defaults(const ir_declaration& declaration) const -> bool;

private:
    // The concepts that `declaration` names, by its bindings: with `head` only
    // those in its template head, with `signature` those in its template head
    // or signature.
    [[nodiscard]] auto named_concepts(const ir_declaration& declaration, bool head,
                                      bool signature = false) const -> std::vector<symbol_id>;
    // Whether a binding in the template head of `declaration`, in its
    // parameters' defaults or, without `defaults`, outside them, satisfies
    // `predicate(binding, layout_.bound_to(binding))`.
    [[nodiscard]] auto names_in_head(const ir_declaration& declaration, bool defaults,
                                     const auto& predicate) const -> bool;
    // Makes late each concept in `pending` and those that name a late concept,
    // transitively.
    auto add_dependent_concepts(std::vector<symbol_id> pending) -> void;

    const ir_detail::emitted_declarations declarations_;
    const program_layout& layout_;
    const cpp1_neighbors& neighbors_;
    const declaration_bindings& bindings_;
    // The concepts, the concepts that name each, and those that are late.
    std::unordered_set<symbol_id> concepts_;
    std::unordered_map<symbol_id, std::vector<symbol_id>> users_;
    std::unordered_set<symbol_id> late_concepts_;
    // The types whose template heads or signatures name a concept.
    std::unordered_set<symbol_id> constrained_;
    // The types whose template heads or `requires` clauses call a UFCS
    // function object, or whose template heads, `requires` clauses or template
    // parameter defaults name a type alias or constant that is not defined
    // early or what a later Cpp1 line declares.
    std::set<const ir_declaration*> heads_named_late_;
};

// The forms in which a declaration is rendered where the layout places it.
class declaration_forms final {
public:
    declaration_forms(const program_layout& layout, const type_heads& heads,
                      const lowering_options& options, const lowering_context& context,
                      const scope_model& scopes, std::string_view returns_space)
        : layout_{layout}, heads_{heads}, options_{options}, context_{context}, scopes_{scopes},
          returns_space_{returns_space} {}
    declaration_forms(const declaration_forms&) = delete;
    auto operator=(const declaration_forms&) -> declaration_forms& = delete;

    // The forward declarations of `stage` in `declaration`, in its namespaces.
    [[nodiscard]] auto type_declarations(const ir_declaration& declaration, type_stage stage) const
        -> line_text;
    // What declares or defines `declaration` where it is in the source order.
    // With `ahead_of`, the declaration is defined ahead of that one. With
    // `late`, a type defined late is rendered, which is otherwise left to the
    // definitions.
    [[nodiscard]] auto definition(const ir_declaration& declaration,
                                  const ir_declaration* ahead_of = nullptr, bool late = false) const
        -> line_text;

private:
    const program_layout& layout_;
    const type_heads& heads_;
    const lowering_options& options_;
    const lowering_context& context_;
    const scope_model& scopes_;
    std::string_view returns_space_;
};

// What the Cpp1 text that lowering produced names, which the ordering of the
// definitions and the function expressions' placeholders read.
class rendered_names final {
public:
    rendered_names(const cpp1_neighbors& neighbors, const scope_model& scopes,
                   const declaration_bindings& bindings,
                   const function_expressions& expressions);
    rendered_names(const rendered_names&) = delete;
    auto operator=(const rendered_names&) -> rendered_names& = delete;

    // The names in `rendered`, but those qualified by `cpp2::`, with the names
    // in the source of each function expression it holds a placeholder of. A
    // macro names the words of its definition.
    [[nodiscard]] auto names_in(const line_text& rendered) const -> std::set<std::string>;
    // The names by which the Cpp1 text of `declaration`, an object or a
    // type, names only itself or its members: its own name, its
    // declarator, since an object that reads itself is an error, and for a
    // type its members' names, which hide an outer declaration in it, unless
    // a binding of its text qualifies one as another declaration's, `::k` or
    // `n::k`, not a type's member's, `t::k`.
    [[nodiscard]] auto own_names(const ir_declaration& declaration) const -> std::set<std::string>;

private:
    const cpp1_neighbors& neighbors_;
    const scope_model& scopes_;
    const declaration_bindings& bindings_;
    const function_expressions& expressions_;
};

// What is emitted with the type declarations, before every other declaration:
// the concepts that are not defined in source order, and the type aliases and
// constants defined early.
//
// A namespace-scope type alias or `==` constant that a concept or the template
// head or `requires` clause of a type names is defined after the type
// declarations, before those, with the aliases and constants it names, when
// no Cpp1 line before it may declare what it names and it names no other
// object, function or Cpp1 declaration, nor a type declared after it, and, if
// a constant, no type. So is every type alias that can be, as the types it
// names are declared there, so that it is ordered like a type.
class early_definitions final {
public:
    // A declaration with the namespaces that enclose it.
    struct namespace_member final {
        const ir_declaration* declaration = nullptr;
        std::vector<const ir_declaration*> path;
    };
    // A declaration to emit in its namespaces, with its text.
    struct emitted final {
        const namespace_member* member = nullptr;
        line_text text;
    };

    early_definitions(const ir_program& program, type_heads& heads,
                      const declaration_forms& forms, const cpp1_neighbors& neighbors, const scope_model& scopes,
                      const declaration_bindings& bindings, const lowering_options& options,
                      std::uint32_t code_begin);
    early_definitions(const early_definitions&) = delete;
    auto operator=(const early_definitions&) -> early_definitions& = delete;

    // Whether the namespace member `declaration` is declared or defined early.
    [[nodiscard]] auto is_moved(const ir_declaration& declaration) const -> bool {
        return moved_.contains(&declaration);
    }
    // Marks a using-directive emitted first.
    auto move(const ir_declaration& declaration) -> void { moved_.insert(&declaration); }
    // Defines `root` early, if it can be and is not yet, after the candidates
    // it names: what to emit, in order.
    auto define(const namespace_member& root) -> std::vector<emitted>;
    // Defines early what the signature of the type or concept `declaration`
    // names, or the text of a concept.
    auto define_named_by(const ir_declaration& declaration) -> std::vector<emitted>;
    // The type aliases that may be defined early, in source order.
    [[nodiscard]] auto type_aliases() const -> std::vector<const namespace_member*>;
    // Once the early definitions are emitted: makes late the concepts and type
    // heads that name a candidate not defined early.
    auto decide_late_heads() -> void;
    // The concepts that are not late, in source order, each after the later
    // ones it names.
    [[nodiscard]] auto concepts_in_order() const -> std::vector<emitted>;

private:
    // A candidate and the others declared with its name in its scope, as in
    // the other branch of a conditional region.
    using candidate_group = std::vector<const namespace_member*>;
    // The candidates that `declaration` names, each with the others of its
    // name in its scope, in source order: by its bindings, with `head` only
    // those in its template head.
    [[nodiscard]] auto named_candidates(const ir_declaration& declaration, bool head) const
        -> std::vector<candidate_group>;
    // Whether the type alias `alias` names a type declared here, directly or
    // through other aliases, whose members it then needs complete.
    [[nodiscard]] auto aliases_type_here(const ir_declaration& alias) const -> bool;
    // Whether `declaration` is defined early; one being decided is not.
    auto decide_early(const ir_declaration& declaration) -> nested_call<bool>;
    // Whether one of `groups` has no candidate defined early.
    [[nodiscard]] auto names_late_candidate(const std::vector<candidate_group>& groups) const -> bool;

    const ir_detail::emitted_declarations declarations_;
    type_heads& heads_;
    const declaration_forms& forms_;
    const cpp1_neighbors& neighbors_;
    const scope_model& scopes_;
    const declaration_bindings& bindings_;
    const lowering_options& options_;
    std::uint32_t code_begin_ = 0;
    // The concepts that are not late when the early definitions are decided,
    // in source order, and their indexes by symbol.
    std::vector<namespace_member> concepts_;
    std::unordered_map<symbol_id, std::size_t> concept_of_;
    // The type aliases and constants that may be defined early, by name and
    // by symbol.
    std::multimap<std::string, namespace_member> candidates_;
    std::unordered_map<symbol_id, const namespace_member*> candidate_of_;
    // The types first declared after the type declarations.
    std::unordered_set<symbol_id> types_declared_late_;
    // Each candidate decided, with whether it is defined early.
    std::map<const ir_declaration*, bool> early_;
    // The aliases `aliases_type_here` is following.
    mutable chain<const ir_declaration*> aliasing_;
    // The namespace members that the early phase declares or defines, and
    // those of them defined with the type declarations, before every member.
    std::set<const ir_declaration*> moved_;
    std::set<const ir_declaration*> early_objects_;
};

}
