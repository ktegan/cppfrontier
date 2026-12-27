#pragma once

#include <cppfrontier/cpp1_model.hpp>
#include <cppfrontier/ir.hpp>

#include <cstdint>
#include <functional>
#include <map>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <tuple>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "declaration_bindings.hpp"
#include "declaration_order.hpp"
#include "early_definitions.hpp"
#include "layout.hpp"
#include "lowering.hpp"
#include "operator_calls.hpp"
#include "operator_needs.hpp"
#include "scope_model.hpp"
#include "ufcs_objects.hpp"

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
        // it, its index in `definitions_`.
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

    // `top_index` is the index of the first line after the leading lines. With
    // `reports_cycles`, the cycles that no split breaks are `cycle_errors`.
    piece_graph(const program_analyses& known, const program_layout& layout,
                const early_definitions& early, const declaration_forms& forms,
                const function_expression_index& expressions, const lowering_options& options,
                const std::string& header_guard, std::size_t top_index, bool reports_cycles);
    piece_graph(const piece_graph&) = delete;
    auto operator=(const piece_graph&) -> piece_graph& = delete;

    [[nodiscard]] auto piece(std::size_t node) const -> const output_piece& { return pieces_[node]; }
    // The order of the pieces.
    [[nodiscard]] auto order() const -> const first_need_order& { return order_; }
    // Where piece `node` is placed by its key.
    [[nodiscard]] auto key_of(std::size_t node) const -> const dependency_graph::key& {
        return graph_.key_of(node);
    }
    // Where it is placed in the order: before the first piece that needs it.
    [[nodiscard]] auto placed_at(std::size_t node) const -> const dependency_graph::key& {
        return graph_.key_of(order_.placed_by[node]);
    }
    // Moves out the text of piece `node`, with its calls of function objects.
    [[nodiscard]] auto take_text(std::size_t node) -> line_text;
    // A cycle that no split breaks has no order Cpp1 compiles; one is
    // reported for each set of pieces that need each other.
    [[nodiscard]] auto cycle_errors() const -> const std::vector<diagnostic>& { return cycle_errors_; }
    // The lambda of the function expression `name`: one outside function
    // bodies calls the function objects of the piece that holds it.
    [[nodiscard]] auto lambda(const std::string& name) const -> std::optional<rendered_lambda>;

private:
    // The calls by name and member calls in the source of `declaration`, by
    // where their names are.
    using call_map = std::map<std::pair<std::uint32_t, std::uint32_t>, function_call>;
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
    // Adds the UFCS function objects and their edges: an object follows
    // softly the declarations of the functions and using-declarations of its
    // callee's name of its namespace and those enclosing it, and the runs of
    // Cpp1 lines its users follow, and its users follow it.
    auto add_ufcs_objects() -> void;
    class definition_groups;
    // The edges of a cycle, in order.
    using edge_cycle = std::vector<dependency_graph::edge_id>;
    // Breaks the cycles; those that no split breaks. A cycle loses the soft
    // edges of its earliest piece that has any, else the edges of its
    // earliest piece on the others. A function's definition that loses one on
    // a function it calls needs it declared instead, and the functions it was
    // cut from are then defined together: what needs one defined, to evaluate
    // it, follows those that no other of them needs.
    [[nodiscard]] auto break_dependency_cycles() -> std::vector<edge_cycle>;
    // Cuts the soft edges of the first piece of `cycle` that has any. A piece
    // cut from an operator set follows those of its functions it does not
    // follow softly in the cycle; the set's own edges are not cut.
    auto split_cycle(std::span<const std::size_t> cycle, definition_groups& groups) -> bool;
    // Adds edges from what needs a function of a group to those of the group
    // that no other of it needs.
    auto follow_groups(definition_groups& groups) -> void;
    auto report_cycles(const std::vector<edge_cycle>& cycles) -> void;
    // Types of one piece that hold each other whole, as a type and a nested
    // type defined after it, or a type itself, have no order either.
    auto report_held_types() -> void;
    // Piece `node`, and the type `type` in it, for an error.
    [[nodiscard]] auto describe(std::size_t node) const -> std::string;
    [[nodiscard]] auto describe_type(std::size_t node, const ir_declaration& type) const
        -> std::string;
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
    // The text of a declaration whose bindings a piece holds: all of it, or
    // only its declaration, which needs declared only what it names other than
    // as a qualifier or in a default argument.
    enum class bound_text : std::uint8_t { declaration, whole };
    // The pieces that edges are added to: any, or those that are not definitions.
    enum class edge_targets : std::uint8_t { any, declarations };
    // The edges of piece `from` by the bindings of `declaration`.
    auto add_bound_edges(std::size_t from, const ir_declaration& declaration, bound_text text,
                         edge_targets targets) -> void;
    // Notes that piece `index` calls the function object of `binding`.
    auto add_object_call(std::size_t index, const declaration_binding& binding) -> void;
    // Those of a type: of its text in its definition (`in_class_parts`).
    auto add_type_edges(std::size_t from, const ir_declaration& type, edge_targets targets) -> void;
    // Calls `visit(declaration, text)` for the parts of `type`'s definition:
    // the type and its members, all of whose bindings it holds, but the
    // functions and aliases defined outside it and the functions without a
    // body, as a pure virtual one, which hold only their declarations, and
    // not its nested types defined after it.
    auto in_class_parts(const ir_declaration& type,
                        const std::function<void(const ir_declaration&, bound_text)>& visit) const -> void;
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
    [[nodiscard]] auto place_of(const output_piece& value) const -> piece_place;
    // Makes the calls of function objects in `text` of the piece `value`.
    auto call_ufcs_objects(const output_piece& value, line_text& text) const -> void;

    std::vector<output_piece> pieces_;
    // The definitions, in source order: a type defined late, the out-of-line
    // members of a type, a function not defined in place, an object and a
    // constant defined late.
    std::vector<line_chunk> definitions_;
    std::vector<diagnostic> cycle_errors_;
    first_need_order order_;
    const ir_detail::emitted_declarations declarations_;
    const source_text& source_;
    const cpp1_model& cpp1_;
    const scope_model& scopes_;
    const declaration_bindings& bindings_;
    const declaration_scan& scan_;
    const cpp1_neighbors& neighbors_;
    const program_layout& layout_;
    const declaration_forms& forms_;
    const early_definitions& early_;
    const function_expression_index& expressions_;
    const lowering_context& context_;
    const lowering_options& options_;
    std::string_view returns_space_;
    std::size_t top_index_ = 0;
    const region_chains chains_;
    const operator_need_finder operator_needs_;
    ufcs_objects ufcs_objects_;
    dependency_graph graph_;
    // The piece that declares and the one that defines each declaration, the
    // piece whose text holds each member, and the declaration at namespace
    // scope that holds each, itself for those.
    std::unordered_map<const ir_declaration*, std::size_t> declaring_piece_;
    std::unordered_map<const ir_declaration*, std::size_t> defining_piece_;
    std::unordered_map<const ir_declaration*, std::size_t> member_piece_;
    std::unordered_map<const ir_declaration*, const ir_declaration*> leaf_of_;
    // What is known of each of `definitions_`.
    struct definition_info final {
        // The namespaces around it, and the declaration at namespace scope that holds it.
        std::vector<const ir_declaration*> path;
        const ir_declaration* leaf = nullptr;
        std::size_t piece = 0;
        // The names it uses only in member calls `x.f()` of an unknown function.
        std::set<std::string> member_names;
        operator_callees operators;
        std::unordered_set<const ir_declaration*> certain_operators;
        // A constant, or an object first declared there.
        bool is_constant = false;
        // A function whose result type is deduced, constexpr or first declared there.
        bool is_deduced = false;
        // A template's, or in a type template's, whose body is instantiated where it is used.
        bool is_templated = false;
    };
    std::vector<definition_info> infos_;
    // The declarations other than functions at namespace scope by qualified
    // name, more than one of which are in different conditional branches.
    std::unordered_map<std::string, std::vector<const ir_declaration*>> alternates_;
    std::unordered_map<const ir_declaration*, const std::vector<const ir_declaration*>*> alternates_of_;
    // The runs of Cpp1 lines, and the declarations between them. A run of
    // only Cpp1 code, comments and empty lines is split before each code line
    // outside Cpp1 braces that follows a statement's end, so a declaration
    // may come between two Cpp1 declarations.
    std::vector<std::size_t> runs_;
    // The type that declares each member, and, for each piece, the types
    // in it whose data members hold a type of it whole (piece, holder, held).
    std::unordered_map<const ir_declaration*, const ir_declaration*> type_of_member_;
    std::vector<std::tuple<std::size_t, const ir_declaration*, const ir_declaration*>> held_in_piece_;
    // The pieces of the functions that declare the implementations of a trait.
    std::unordered_map<symbol_id, std::set<std::size_t>> implementations_;
    // Those of the traits that included headers declare.
    std::set<std::size_t> header_implementations_;
    std::multimap<std::string, std::size_t> deduced_;
    // Objects keep their order, which is their order of initialization.
    std::vector<std::size_t> objects_;
    // The deduced operator functions of each name a definition may call any of.
    std::map<std::string, std::vector<std::size_t>> deduced_operators_;
    // Each operator set by its name and need, and the pieces it follows.
    std::map<std::pair<std::string, binding_need>, std::size_t> operator_sets_;
    std::unordered_map<std::size_t, std::unordered_set<std::size_t>> operator_set_members_;
    // The definition of each declaration, by symbol.
    std::unordered_map<symbol_id, std::size_t> chunk_of_;
    // The definition of each type defined late, and those of
    // `late_result_chunks` by symbol.
    std::unordered_map<const ir_declaration*, std::size_t> late_chunk_;
    mutable std::unordered_map<symbol_id, std::vector<std::size_t>> late_result_chunks_;
    // The pieces that call function objects, with each callee, and the last
    // later line that declares what such a call names, or 0.
    std::map<std::pair<std::size_t, std::string>, std::uint32_t> object_calls_;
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
};

}
