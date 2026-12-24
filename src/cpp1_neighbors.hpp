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

#include "cpp1_text.hpp"
#include "declaration_bindings.hpp"
#include "operator_calls.hpp"
#include "scope_model.hpp"

// What a program's source holds around its declarations: its tokens, the
// conditional regions and the Cpp1 lines, for what decides where each
// declaration is emitted (layout.hpp).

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

// The name that the using-declaration `declaration` declares, or `_` for a using-directive.
[[nodiscard]] inline auto using_declared_name(const ir_declaration& declaration) -> std::string {
    return std::string{detail::simple_name(declaration.using_name)};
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
    // The index of the first of `lines` lines copied after the definitions:
    // that of the first that ends one of the ambient regions, such as a header
    // guard's `#endif`, or `lines`.
    [[nodiscard]] auto tail_index(std::size_t lines) const -> std::size_t {
        for (const auto region : ambient_) {
            lines = std::min<std::size_t>(lines, regions_.regions[region].end - 1);
        }
        return lines;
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
    // Whether a binding of `declaration`, or only of its piece `piece`, names, by its first part, what a Cpp1 line may declare: a name not bound
    // to a Cpp2 declaration or parameter, after an `#include` or import, or
    // one a Cpp1 line before the declaration holds.
    [[nodiscard]] auto binds_cpp1(const ir_declaration& declaration,
                                  std::optional<binding_piece> piece = std::nullopt) const -> bool;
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

}
