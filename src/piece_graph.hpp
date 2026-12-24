#pragma once

#include <cppfrontier/cpp1_model.hpp>
#include <cppfrontier/ir.hpp>

#include <cstdint>
#include <functional>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <tuple>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "declaration_bindings.hpp"
#include "declaration_order.hpp"
#include "layout.hpp"
#include "lowering.hpp"
#include "operator_calls.hpp"
#include "scope_model.hpp"

// The order of the output after the type declarations, for the emitter
// (emitter.cpp).

namespace cppfrontier {

// The rest of the output is ordered as one graph: the runs of Cpp1 lines
// between the declarations, the declarations at namespace scope, and, after
// them, the definitions. A piece follows the pieces it needs, by its bindings,
// and otherwise comes where it is, or as early as the first piece that needs
// it; a run of Cpp1 lines follows the pieces before it.
class piece_graph final {
public:
    // A run of Cpp1 lines, a declaration, a definition or a UFCS function object.
    struct output_piece final {
        // The declaration, the type of a lazy member's definition, or null
        // for a run of Cpp1 lines and a UFCS function object.
        const ir_declaration* declaration = nullptr;
        // The namespaces that enclose it.
        std::vector<const ir_declaration*> path;
        line_text text;
        std::uint32_t line = 0;
        std::uint32_t end_line = 0;
        // For a definition, which follows the declarations unless one needs
        // it, its index in `definitions`.
        std::size_t chunk = dependency_graph::none;
        // For a nested type defined after its type, that type.
        const ir_declaration* enclosing = nullptr;
        // For a run, its source line indexes, whether a piece before it
        // may follow it: it has no directive other than `#include`, `#define`,
        // `#undef`, `#error`, `#warning` and the conditional groups it holds
        // whole, and no
        // using-directive, and the macros it defines or undefines.
        std::size_t first_index = 0;
        std::size_t end_index = 0;
        bool passable = false;
        std::vector<std::string> macros;
        // For a UFCS function object, its callee.
        std::string ufcs_callee;
        // For an operator set, the name of its functions: a piece of no text
        // that follows them, which the pieces that may call any of them follow.
        std::string operators;
        [[nodiscard]] auto is_definition() const -> bool { return chunk != dependency_graph::none; }
        [[nodiscard]] auto is_operator_set() const -> bool { return !operators.empty(); }
        [[nodiscard]] auto is_run() const -> bool {
            return declaration == nullptr && ufcs_callee.empty() && operators.empty();
        }
    };

    piece_graph(const ir_program& input, const source_text& source,
                const cpp1_model& cpp1, const scope_model& scopes,
                const declaration_bindings& bindings, const declaration_scan& scan,
                const cpp1_neighbors& neighbors, const program_layout& layout,
                const type_heads& heads, const declaration_forms& forms,
                const early_definitions& early,
                const function_expressions& expressions, const lowering_context& context,
                const lowering_options& options, std::string_view returns_space,
                const std::string& header_guard, std::size_t top_index, std::size_t tail_index);
    piece_graph(const piece_graph&) = delete;
    auto operator=(const piece_graph&) -> piece_graph& = delete;

    // The pieces, and their order.
    std::vector<output_piece> pieces;
    // The definitions, in source order: a type defined late, the out-of-line
    // members of a type, a function not defined in place, an object and a
    // constant defined late.
    std::vector<line_chunk> definitions;
    // A cycle that no split breaks has no order Cpp1 compiles; one is
    // reported for each set of pieces that need each other.
    std::vector<diagnostic> order_diagnostics;
    first_need_order order;
    // Where piece `node` is placed by its key.
    [[nodiscard]] auto key_of(std::size_t node) const -> const dependency_graph::key& {
        return graph_.key_of(node);
    }
    // `text` of the piece `value` with its calls of function objects.
    auto call_ufcs_objects(const output_piece& value, line_text& text) const -> void;
    // A definition that follows the Cpp1 lines is compiled after them, in
    // copies of the conditional directives that enclose it: a later `#define`
    // or `#undef` of a macro that such a directive tests, or that its body
    // names and an earlier `#define` defines, changes it.
    // Reports a macro changed before the definition `value`.
    auto check_changed_macros(const output_piece& value) -> void;
    // The lambda of the function expression `name`: one outside function
    // bodies calls the function objects of the piece that holds it.
    [[nodiscard]] auto lambda(const std::string& name) const -> std::optional<rendered_lambda>;

private:
    // The calls by name and member calls in the source of `declaration`, by
    // where their names are.
    using call_map = std::map<std::pair<std::uint32_t, std::uint32_t>, function_call>;
    // A UFCS call of a piece whose binding calls a function object
    // (`declaration_binding::function_object`), which the renderer marks
    // `CPP2_UFCS_OBJECT(f)`, calls one for `f` of the piece's namespace and
    // conditional regions, so that each
    // declaration of a template names the same one, unless `f` names a member
    // of a type of the piece's outermost declaration. The object follows
    // softly the declarations of the functions and using-declarations named
    // `f` of its namespace and those enclosing it, and the runs of Cpp1 lines
    // its users follow, and its users follow it. A namespace is by its
    // qualified name, the same in each of its blocks.
    using ufcs_object_id = std::tuple<std::string, const std::vector<std::size_t>*, std::string>;
    // Makes the pieces: the runs of Cpp1 lines, the declarations at namespace scope
    // and the definitions.
    auto collect_pieces() -> void;
    // Adds the edges of each piece by its bindings.
    auto add_binding_edges() -> void;
    // A piece follows a using-directive before it in a namespace that encloses it.
    auto add_directive_edges() -> void;
    // Fills `implementations_`.
    auto index_implementations() -> void;
    // An implementation of a trait needs its type, and the functions a trait
    // adds to a type need the associated types they name.
    auto add_trait_edges() -> void;
    // A piece needs the namespace-scope operator functions it may call, which its
    // bindings do not show: defined to evaluate a constant, and in a function's
    // body as it needs a function it calls. A call that may call any of its
    // name follows them through their operator set, but for one of them.
    auto add_operator_edges() -> void;
    // The operator set of the namespace-scope functions named `name`, which
    // follows softly each of them as `need`.
    [[nodiscard]] auto operator_set(const std::string& name, binding_need need) -> std::size_t;
    // A piece needs what it names through a macro, which its bindings do not show,
    // as a definition would.
    auto add_macro_edges() -> void;
    // A run follows the run before it and the pieces between, a piece before it
    // that it names or past which it may change what that piece means firmly; a
    // piece follows the last run before it that may declare or include what it names.
    auto add_run_edges() -> void;
    // A run follows softly the later declarations it names (see the definition).
    auto add_run_use_edges() -> void;
    // Indexes the definitions by what they define and name.
    auto index_definitions() -> void;
    // Each definition follows the constants and deduced functions it names, and an
    // object the object before it.
    auto add_definition_edges() -> void;
    // Adds the UFCS function objects and their edges.
    auto add_ufcs_objects() -> void;
    // Breaks the cycles, and reports those that no split breaks.
    auto break_dependency_cycles() -> void;
    // A type-scope constant of deduced type is defined in its type, where its
    // type's member functions are not defined yet, so its value, outside a
    // function expression, cannot call one.
    auto check_deduced_constants() -> void;
    // A member's declaration is in its type, and in the types enclosing it,
    // which are incomplete there, so it cannot evaluate their member
    // functions or their constants defined after them.
    // A name of a function or object where a declaration's type is written.
    auto check_values_as_types() -> void;
    auto check_incomplete_type_evaluations() -> void;
    // Finds the first line that defines each macro.
    auto index_macros() -> void;
    // The operator functions that `declaration` may call where it is defined:
    // for a type, those its constants may call, at any depth, which Cpp1 may
    // evaluate in the type or right after it, but not those of a constant
    // defined after the types, and for a namespace, those of its members.
    // A signature's `sizeof` or `alignof` of an operator call needs the
    // types of the operator's signature complete, `measured` holding those
    // operators, as a default argument's call does.
    struct operator_needs final {
        std::vector<std::pair<const ir_declaration*, binding_need>> functions;
        std::unordered_map<const ir_declaration*, std::size_t> indexes;
        // The names of the calls that may call any function of their name.
        std::map<std::string, binding_need> any_named;
        std::unordered_set<const ir_declaration*> certain;
        std::unordered_set<const ir_declaration*> measured;
    };
    auto defined_operators(const ir_declaration& declaration, binding_need need,
                           operator_needs& result, bool signature = false) const -> void;
    // The operator functions that the source of `value`, or its part
    // `part`, may call (`declaration_scan::operator_targets`), with those
    // that the values of the alias templates it names may call, which a use
    // instantiates.
    [[nodiscard]] auto operator_targets(const ir_declaration& value, std::optional<source_span> part,
                                        std::unordered_set<const ir_declaration*>* certain) const
        -> operator_callees;
    // The alias templates that the bindings of `value` name, by where.
    [[nodiscard]] auto alias_templates_named(const ir_declaration& value) const
        -> const std::vector<std::pair<source_order, const ir_declaration*>>&;
    // The operands of the `sizeof`s and `alignof`s in the source text `span`.
    [[nodiscard]] auto measured_operands(const source_span& span) const -> std::vector<source_span>;
    [[nodiscard]] auto add_piece(output_piece value, dependency_graph::key at) -> std::size_t;
    [[nodiscard]] static auto find_piece(const std::unordered_map<const ir_declaration*, std::size_t>& map,
                           const ir_declaration* value) -> std::size_t;
    auto add_definitions(const ir_declaration& leaf, const std::vector<const ir_declaration*>& path) -> void;
    auto add_leaf(const ir_declaration& leaf, std::vector<const ir_declaration*>& path) -> void;
    auto add_edge(std::size_t from, std::size_t to, std::optional<binding_need> need,
                  bool weak = false) -> void;
    [[nodiscard]] auto named_calls(const ir_declaration& declaration) const -> call_map;
    // Whether the name `f` of a call `x.f(args)` calls a known function:
    // `f(x, args)` when `x` visibly has no member `f`, else a member function
    // `f` of `x`'s type.
    [[nodiscard]] static auto known_member_call(const name_resolution& name) -> bool;
    // The call by name that `name` makes, of the calls `calls`: `f(args)`,
    // and for a known member call `x.f(args)`, `f(x, args)` or the member's
    // `args`; none for another use.
    [[nodiscard]] auto call_by(const name_resolution& name, const call_map& calls) const
        -> std::optional<function_call>;
    // The overloads of the function `target` that `name` may call, of the
    // calls `calls`: those `call_overloads` selects for its call, and all
    // for another use.
    [[nodiscard]] auto called_overloads(const scope_model::entry& target, const name_resolution& name,
                          const call_map& calls) const -> std::vector<const scope_model::entry*>;
    // The piece that a piece that needs `target` declared, complete or
    // defined follows, if any. The types and the concepts and aliases emitted
    // with them are declared already.
    [[nodiscard]] auto provider(const ir_declaration& target, binding_need need) const -> std::size_t;
    // Whether `at` is in a parameter of `function` that has a default
    // argument, which its declaration needs as its definition does, or with
    // `default_argument` in the default argument.
    [[nodiscard]] auto in_defaulted_parameter(const ir_declaration& function, source_position at,
                                              bool default_argument = false) const -> bool;
    // The edges of piece `from` by the bindings of `value`: all of them, or
    // only those of its declaration, which needs declared only what it names
    // other than as a qualifier or in a default argument. With
    // `declarations`, only those on pieces that are not definitions.
    auto add_bound_edges(std::size_t from, const ir_declaration& declaration, bool all,
                         bool declarations) -> void;
    // Notes that piece `index` calls the function object of `binding`.
    auto add_object_call(std::size_t index, const declaration_binding& binding) -> void;
    // Those of a type: of its text in its definition (`in_class_parts`).
    auto add_type_edges(std::size_t from, const ir_declaration& type, bool declarations) -> void;
    // Calls `visit(declaration, all)` for the parts of `type`'s definition:
    // the type and its members, all of whose bindings it holds, but the
    // functions and aliases defined outside it and the functions without a
    // body, as a pure virtual one, which hold only their declarations, and
    // not its nested types defined after it.
    auto in_class_parts(const ir_declaration& type,
                        const std::function<void(const ir_declaration&, bool)>& visit) const -> void;
    // Whether a chunk defines a function or object, rather than a lazy member.
    [[nodiscard]] auto defines_entity(std::size_t index) const -> bool;
    [[nodiscard]] auto chunk(const scope_model::entry* entry) const -> std::size_t;
    // What a definition with bindings, by those of `defined`, waits for:
    // the constants and the deduced functions, with their overloads, that its names bind to; for a type it names,
    // what its template head names and, for an object, its deduced
    // constructors; what the type aliases it names name; the types
    // defined late that it names, but as only declared, and those whose
    // members it names, or that the result type of a function it calls or
    // the declared type of an object it names names; and by name, the
    // deduced functions a call may find that lookup does not show.
    auto bound_waits(std::size_t index, const ir_declaration& defined,
                     std::map<std::size_t, bool>& waited) const -> void;
    // The definitions of the types defined late that the result type of the
    // function `entry`, or the declared type of the object `entry`, names.
    [[nodiscard]] auto late_result_chunks(const scope_model::entry& entry) const
        -> const std::vector<std::size_t>&;
    // Each definition follows the constants and deduced functions it names,
    // and an object the object before it. A call of a function that needs it
    // only declared, as a member call `x.f()`, which may call a member
    // rather than `f`, a call of one whose result type is declared, or a
    // call that may select another overload, is what a cycle loses first.
    auto add_definition_edge(std::size_t index, std::size_t other, bool possible = false) -> void;
    [[nodiscard]] static auto qualified_space(const std::vector<const ir_declaration*>& path, std::size_t size)
        -> std::string;
    [[nodiscard]] auto ufcs_object_key(const output_piece& value, std::string_view callee) const
        -> std::optional<ufcs_object_id>;
    [[nodiscard]] auto ufcs_object_name(std::string_view space, const std::vector<std::size_t>* chain,
                                        std::string_view callee) const
        -> std::string;
    // The first line after `from` that changes a macro of `words`, or one
    // they name, that line `at` may be compiled with.
    [[nodiscard]] auto changed_after(std::uint32_t from, std::uint32_t at, std::set<std::string> words) const
        -> std::optional<std::uint32_t>;
    [[nodiscard]] auto directive_at(std::uint32_t line) const -> std::string;

    const ir_detail::emitted_declarations declarations_;
    const source_text& source_;
    const cpp1_model& cpp1_;
    const directive_regions& regions_;
    const scope_model& scopes_;
    const declaration_bindings& bindings_;
    const declaration_scan& scan_;
    const cpp1_neighbors& neighbors_;
    const program_layout& layout_;
    const type_heads& heads_;
    const declaration_forms& forms_;
    const early_definitions& early_;
    const function_expressions& expressions_;
    const lowering_context& context_;
    const lowering_options& options_;
    std::string_view returns_space_;
    const std::string& header_guard_;
    std::size_t top_index_ = 0;
    std::size_t tail_index_ = 0;
    region_chains chains_;
    dependency_graph graph_;
    // The piece that declares and the one that defines each declaration, the
    // piece whose text holds each member, and the declaration at namespace
    // scope that holds each, itself for those.
    std::unordered_map<const ir_declaration*, std::size_t> declaring_piece_;
    std::unordered_map<const ir_declaration*, std::size_t> defining_piece_;
    std::unordered_map<const ir_declaration*, std::size_t> member_piece_;
    std::unordered_map<const ir_declaration*, const ir_declaration*> leaf_of_;
    std::vector<std::vector<const ir_declaration*>> paths_;
    std::vector<const ir_declaration*> definition_leaf_;
    // The declarations other than functions at namespace scope by qualified
    // name, more than one of which are in different conditional branches.
    std::unordered_map<std::string, std::vector<const ir_declaration*>> alternates_;
    std::unordered_map<const ir_declaration*, const std::vector<const ir_declaration*>*> alternates_of_;
    // The runs of Cpp1 lines, and the declarations between them. A run of
    // only Cpp1 code, comments and empty lines is split before each code line
    // outside Cpp1 braces that follows a statement's end, so a declaration
    // may come between two Cpp1 declarations.
    std::vector<std::size_t> runs_;
    // The definitions follow the declarations, in source order.
    std::vector<std::size_t> definition_piece_;
    // The edges a cycle loses first (a run's on a piece before it that it may
    // follow, a run's on a definition it names, a definition's on a
    // function it calls that it needs only declared, and a type's on a type
    // it holds only through a Cpp1 template), and what each edge's
    // piece needs of the other, declared, complete or defined, or none when
    // it only follows it.
    std::vector<bool> soft_;
    std::vector<std::optional<binding_need>> edge_needs_;
    // The type that declares each member, and, for each piece, the types
    // in it whose data members hold a type of it whole (piece, holder, held).
    std::unordered_map<const ir_declaration*, const ir_declaration*> type_of_member_;
    std::vector<std::tuple<std::size_t, const ir_declaration*, const ir_declaration*>> held_in_piece_;
    std::unordered_map<symbol_id, const ir_declaration*> declaration_of_;
    // The pieces of the functions that declare the implementations of a trait.
    std::unordered_map<symbol_id, std::set<std::size_t>> implementations_;
    // Those of the traits that included headers declare.
    std::set<std::size_t> header_implementations_;
    std::multimap<std::string, std::size_t> deduced_;
    // Objects keep their order, which is their order of initialization.
    std::vector<std::size_t> objects_;
    // The names each definition uses only in member calls `x.f()` of an
    // unknown function.
    std::vector<std::set<std::string>> member_names_of_;
    std::vector<operator_callees> operators_of_;
    std::vector<std::unordered_set<const ir_declaration*>> certain_operators_of_;
    // The deduced operator functions of each name a definition may call any of.
    std::map<std::string, std::vector<std::size_t>> deduced_operators_;
    // Each operator set by its name and need, and the pieces it follows.
    std::map<std::pair<std::string, binding_need>, std::size_t> operator_sets_;
    std::unordered_map<std::size_t, std::unordered_set<std::size_t>> operator_set_members_;
    mutable std::unordered_map<const ir_declaration*,
                               std::vector<std::pair<source_order, const ir_declaration*>>>
        alias_templates_named_;
    // The definition of each declaration, by symbol, and whether each is a
    // constant or an object first declared there, or a function whose result type is deduced, constexpr or first
    // declared there.
    std::unordered_map<symbol_id, std::size_t> chunk_of_;
    std::vector<bool> is_constant_;
    std::vector<bool> is_deduced_;
    // Whether each definition is a template's, or in a type template's,
    // whose body is instantiated where it is used.
    std::vector<bool> is_templated_;
    // The definition of each type defined late, and those of
    // `late_result_chunks` by symbol.
    std::unordered_map<const ir_declaration*, std::size_t> late_chunk_;
    mutable std::unordered_map<symbol_id, std::vector<std::size_t>> late_result_chunks_;
    std::map<ufcs_object_id, std::size_t> ufcs_objects_;
    // The pieces that call function objects, with each callee, and the last
    // later line that declares what such a call names, or 0.
    std::map<std::pair<std::size_t, std::string>, std::uint32_t> object_calls_;
    mutable std::unordered_map<const ir_declaration*, std::set<std::string, std::less<>>> member_names_;
    // Each overload set that a call names, by its scope and name: its
    // entries, the positions of those not functions, the position of each
    // function's, and its functions indexed.
    struct overload_set final {
        std::vector<const scope_model::entry*> entries;
        std::vector<std::size_t> others;
        std::unordered_map<const ir_declaration*, std::size_t> position;
        call_overloads::overload_index index;
    };
    mutable std::map<std::pair<std::size_t, std::string>, overload_set, std::less<>> overload_sets_;
    // The piece that holds each function expression outside function bodies,
    // whose function objects its lambda calls, and its lambda.
    std::unordered_map<std::string_view, std::size_t> lambda_pieces_;
    std::unordered_map<std::string_view, rendered_lambda> lambda_texts_;
    // The first line that defines each macro.
    std::map<std::string_view, std::uint32_t, std::less<>> first_definitions_;
    // The words each conditional region's directives test, by region.
    std::map<std::size_t, std::set<std::string>> tested_words_;
    // The regions whose changed macros are reported.
    std::set<std::size_t> reported_regions_;
};

// The callee `f` of each `CPP2_UFCS_OBJECT(f)` in `text` (see `render_ufcs`)
// with its offset and length, in order.
auto ufcs_object_calls(std::string_view text)
    -> std::vector<std::tuple<std::size_t, std::size_t, std::string_view>>;

// `text` with each `CPP2_UFCS_OBJECT(f)` replaced by the function object
// `object(f)` names, or by `CPP2_UFCS_NONLOCAL(f)` where that is empty.
auto replace_ufcs_objects(line_text& text, const auto& object) -> void {
    text.replace_each([&](const std::string& piece, std::vector<line_text::replacement>& result) {
        for (const auto& [at, size, callee] : ufcs_object_calls(piece)) {
            auto name = object(callee);
            result.push_back({at, size, name.empty()
                ? "CPP2_UFCS_NONLOCAL(" + std::string{callee} + ")" : std::move(name)});
        }
    });
}

}
