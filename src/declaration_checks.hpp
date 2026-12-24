#pragma once

#include <cppfrontier/ast.hpp>
#include <cppfrontier/cpp1_model.hpp>
#include <cppfrontier/diagnostic.hpp>
#include <cppfrontier/ir.hpp>
#include <cppfrontier/source.hpp>

#include <cstdint>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <vector>

#include "declaration_bindings.hpp"
#include "layout.hpp"
#include "lowering.hpp"
#include "scope_model.hpp"

// The errors of a program that no order of its declarations compiles, other
// than the cycles that `piece_graph` reports.

namespace cppfrontier {

// A name of a function or object where a declaration's type is written.
[[nodiscard]] auto check_values_as_types(const ir_program& program,
                                         const declaration_bindings& bindings,
                                         const declaration_index& declarations)
    -> std::vector<diagnostic>;

// A type-scope constant of deduced type is defined in its type, where its
// type's member functions are not defined yet, so its value, outside a
// function expression, cannot call one.
[[nodiscard]] auto check_deduced_constants(const ir_program& program,
                                           const declaration_bindings& bindings,
                                           const scope_model& scopes) -> std::vector<diagnostic>;

// A member's declaration is in its type, and in the types enclosing it,
// which are incomplete there, so it cannot evaluate their member
// functions or their constants defined after them.
[[nodiscard]] auto check_incomplete_type_evaluations(const ir_program& program,
                                                     const declaration_bindings& bindings,
                                                     const program_layout& layout,
                                                     const function_expression_index& expressions,
                                                     const lowering_context& context)
    -> std::vector<diagnostic>;

// A definition that follows the Cpp1 lines is compiled after them, in
// copies of the conditional directives that enclose it: a later `#define`
// or `#undef` of a macro that such a directive tests, or that its body
// names and an earlier `#define` defines, changes it.
class changed_macros final {
public:
    changed_macros(const source_text& source, const cpp1_model& cpp1,
                   const cpp1_neighbors& neighbors, const declaration_bindings& bindings,
                   std::size_t top_index);
    changed_macros(const changed_macros&) = delete;
    auto operator=(const changed_macros&) -> changed_macros& = delete;

    // The error for a macro changed before the definition of `declaration`,
    // once for each conditional region.
    [[nodiscard]] auto check(const ir_declaration& declaration) -> std::optional<diagnostic>;

private:
    // The first line after `from` that changes a macro of `words`, or one
    // they name, that line `at` may be compiled with.
    [[nodiscard]] auto changed_after(std::uint32_t from, std::uint32_t at,
                                     std::set<std::string> words) const
        -> std::optional<std::uint32_t>;
    [[nodiscard]] auto directive_at(std::uint32_t line) const -> std::string;
    // The words that the directives opening `region`, at the lines `opening`, test.
    [[nodiscard]] auto tested_words(std::size_t region, const std::vector<std::uint32_t>& opening)
        -> const std::set<std::string>&;

    const source_text& source_;
    const cpp1_model& cpp1_;
    const cpp1_neighbors& neighbors_;
    const declaration_bindings& bindings_;
    const region_chains chains_;
    // The first line that defines each macro.
    std::map<std::string_view, std::uint32_t, std::less<>> first_definitions_;
    std::map<std::size_t, std::set<std::string>> tested_words_;
    std::set<std::size_t> reported_regions_;
};

}
