#pragma once

#include <cppfrontier/cpp1_model.hpp>
#include <cppfrontier/ir.hpp>
#include <cppfrontier/source.hpp>

#include <cstdint>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "cpp1_neighbors.hpp"
#include "declaration_bindings.hpp"
#include "declaration_order.hpp"
#include "function_expression_index.hpp"
#include "ir_walk.hpp"
#include "lowering_context.hpp"
#include "member_placement.hpp"
#include "scope_model.hpp"

// The analyses that decide where each declaration of a program is emitted
// and in which forms, for the emitter (emitter.cpp).

namespace cppfrontier {

// What is known of a program before its declarations are placed.
struct program_analyses final {
    const ir_program& program;
    const source_text& source;
    const cpp1_model& cpp1;
    const scope_model& scopes;
    const declaration_bindings& bindings;
    const declaration_scan& scan;
    const cpp1_neighbors& neighbors;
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

    // `context` has no alias decisions, which the layout makes.
    program_layout(const program_analyses& known, const lowering_context& context);
    program_layout(const program_layout&) = delete;
    auto operator=(const program_layout&) -> program_layout& = delete;

    // The innermost namespaces that using-directives, or namespace aliases, name.
    [[nodiscard]] auto directive_namespaces() const
        -> const std::set<std::string>& { return directive_namespaces_; }
    // The Cpp1 using-directives at namespace scope, and the using-declarations
    // in namespace braces, by line.
    [[nodiscard]] auto cpp1_directive_lines() const
        -> const std::vector<cpp1_directive>& { return cpp1_directive_lines_; }
    // A namespace-scope using-directive is emitted before every declaration, so
    // that each in its namespace finds the names it makes visible, unless it
    // names a namespace alias of a namespace not declared in Cpp2, or what a
    // Cpp1 line after the leading lines, before or after it, may declare; then
    // it stays in place, or follows a later such line.
    [[nodiscard]] auto early_directives() const
        -> const std::set<const ir_declaration*>& { return early_directives_; }
    // The namespace, as `::N::_`, that an early directive naming a namespace
    // alias names through it.
    [[nodiscard]] auto early_directive_targets() const
        -> const std::map<const ir_declaration*, std::string>& { return early_directive_targets_; }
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
    // A namespace-scope constexpr function that names nothing declared later,
    // such as a type declared after it, and no function but such a constexpr
    // function before it, is first declared and defined where it appears, so
    // Cpp1 code after it, such as a `static_assert`, and constants can
    // evaluate it, as is one whose result type is deduced and that a later
    // Cpp1 line, object type, data member or type alias names, so that it can
    // call it. The others are declared there and defined with the other
    // functions.
    [[nodiscard]] auto is_defined_in_place(const ir_declaration& declaration) const -> bool;
    // Where the types, their members and their aliases are defined.
    [[nodiscard]] auto placement() const -> const declaration_placement& { return placement_; }
    // Whether each type-scope object alias is defined out of line.
    [[nodiscard]] auto aliases() const -> const alias_decisions& { return aliases_; }
    // A namespace-scope constant that names what is defined after the types (a
    // constexpr member defined late, a type-scope constant defined after all
    // types, a constexpr function that names one, such a constant, or an
    // object first declared at its definition) is
    // defined with the definitions, after what it names, and a constexpr
    // member that names one is defined late, as are its outermost type's
    // constants. A name names what it binds to, and one bound to no
    // declaration of the program each declaration of its name; a constructor
    // is named by its type, and an operator function by its token.
    [[nodiscard]] auto constants_defined_late() const
        -> const std::set<const ir_declaration*>& { return constants_defined_late_; }
    // The namespace functions and objects first declared at their definitions,
    // after the late declarations they name.
    [[nodiscard]] auto declared_at_definition() const
        -> const std::set<const ir_declaration*>& { return declared_at_definition_; }
    // The type of each `operator=` member, which names it as a constructor.
    [[nodiscard]] auto constructed_types() const
        -> const std::map<const ir_declaration*, const ir_declaration*>& { return constructed_types_; }
    // `declaration` and the namespace-scope type aliases that name it,
    // through such aliases.
    [[nodiscard]] auto named_with_aliases(const ir_declaration& declaration) const
        -> std::vector<const ir_declaration*>;
    // The late type that holds each declaration, itself included, by symbol.
    [[nodiscard]] auto late_type_of() const
        -> const std::unordered_map<symbol_id, const ir_declaration*>& { return late_type_of_; }
    // The types and type aliases the type alias `alias` names that it holds
    // whole (`declaration_binding::held`) or qualifies a name by.
    [[nodiscard]] auto alias_held(const ir_declaration& alias) const
        -> std::vector<const scope_model::entry*>;

private:
    // Indexes the declarations by symbol and the names Cpp1 lines declare.
    auto find_names() -> void;
    // Decides which using-directives are emitted early.
    auto decide_directives() -> void;
    // Finds which names each type needs complete.
    auto find_complete_types() -> void;
    // Finds the nested types defined after an outside type they hold whole.
    auto find_late_nested_types() -> void;
    // Indexes the namespace-scope constants and functions by name and symbol.
    auto index_namespace_members() -> void;
    // Decides the types and members defined late.
    auto decide_late_types() -> void;
    // Decides the member aliases defined early.
    auto decide_early_aliases() -> void;
    class late_constants;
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
    [[nodiscard]] static auto may_name(const declaration_binding& binding, const auto& bound,
                                       const auto& named) -> bool;
    // Declarations by symbol, functions by overload set (scope and name),
    // and all by name.
    struct named_set final {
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
                                    const named_set& declarations) const -> bool;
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
                           const named_set& aliases_after,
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
    std::set<std::string> directive_namespaces_;
    std::vector<cpp1_directive> cpp1_directive_lines_;
    std::set<const ir_declaration*> early_directives_;
    std::map<const ir_declaration*, std::string> early_directive_targets_;
    declaration_placement placement_;
    std::set<const ir_declaration*> constants_defined_late_;
    std::set<const ir_declaration*> declared_at_definition_;
    std::map<const ir_declaration*, const ir_declaration*> constructed_types_;
    std::unordered_map<symbol_id, const ir_declaration*> late_type_of_;
    alias_decisions aliases_;
    // The context with `aliases_`.
    const lowering_context context_;
    // The Cpp2 namespace-scope using-directives.
    std::vector<const ir_declaration*> cpp2_directives_;
    // A function whose result type is deduced and that is not constexpr is
    // defined with the other functions, which is late for a call. Types named
    // in `complete` are not late.
    std::set<std::string> deduced_runtime_names_;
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

// Whether `at` is in a parameter of `function` that has a default
// argument, which its declaration needs as its definition does, or with
// `default_argument` in the default argument.
[[nodiscard]] auto in_defaulted_parameter(const ir_declaration& function, source_position at,
                                          const function_expression_index& expressions,
                                          bool default_argument = false) -> bool;

}
