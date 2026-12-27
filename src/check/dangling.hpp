#pragma once

#include <cppfrontier/pipeline.hpp>

#include "check.hpp"
#include "../known_types.hpp"
#include "../scope_model.hpp"

#include <functional>
#include <map>
#include <set>
#include <string_view>
#include <vector>

namespace cppfrontier::safety_detail {

// What a statement, range or catch parameter refers to: the initializer or
// range it names, looked up at `at`; `object` for one that is an object of
// its own, a `copy` statement parameter not of a type visibly a reference, which
// may be a pointer or view its initializer gives; and nothing for another such object, a
// `copy` range parameter, one constructed from a list `(x: T = (args))` or a caught exception.
struct parameter_referent final {
    const parsed_expression* text = nullptr;
    scope_point at;
    bool object = false;
};
// The referents of a function's statement, range and catch parameters, and
// the types known in the program, by which a dereference `o*` of an object
// that owns its pointee refers into the object (`points_into_function`).
struct parameter_referents final {
    std::map<const parameter*, parameter_referent> parameters;
    // The locals and statement parameters that the function assigns, which
    // are not followed to their initializers: `escaping-borrow` follows
    // what they hold where they are returned.
    std::set<const scope_model::entry*> assigned;
    const known_types* types = nullptr;
    // Whether the value of an expression whose type `types` does not know
    // holds its elements (`holds_elements`), by the compiler's types; null
    // before the compile.
    const std::function<bool(const expression_text&, const expression&)>* holds = nullptr;
};

constexpr auto deduced_list_message = std::string_view{
    "a list '(...)' has no type to deduce the return type from - declare the return type, "
    "as '-> T'"};

constexpr auto dangling_capture_message = std::string_view{
    "this function expression outlives the function, so it cannot capture the address of, an "
    "iterator into, or a view into, a local variable or an 'in', 'copy', or 'move' parameter - "
    "capture a copy"};

auto referents_of(const ir_declaration& function, const scope_model& scopes, const known_types& types)
    -> parameter_referents;
auto bound_name(const scope_model::entry& entry, const scope_model& scopes) -> std::string_view;
auto holds_elements(const type_id& type) -> bool;
[[nodiscard]] auto iterated_object(const expression_text& tree, const expression& node)
    -> const expression*;
[[nodiscard]] auto writes_through(const parameter& found) -> bool;
auto returns_into_function(const expression_text& tree, const expression* value,
                           const ir_declaration& function, const ir_program& program,
                           const scope_model& scopes,
                           scope_point at, bool reference,
                           const parameter_referents& referents = {}) -> bool;
auto returns_into_function(const parsed_expression& text, const ir_declaration& function,
                           const ir_program& program, const scope_model& scopes,
                           scope_point at, bool reference,
                           const parameter_referents& referents = {}) -> bool;
auto is_returned_list(const parsed_expression& text) -> bool;
auto check_forward_returns(const statement_list& statements, const ir_declaration& function,
                           const ir_program& program, const scope_model& scopes, const parameter_referents& referents,
                           bool reference, initialization_plan& plan,
                           std::vector<diagnostic>& diagnostics) -> void;
auto check_deduced_list_returns(const statement_list& statements,
                                std::vector<diagnostic>& diagnostics) -> void;
auto owned_return_message(const parsed_expression& text, const ir_declaration& function,
                          const scope_model& scopes, scope_point at,
                          const parameter_referents& referents = {}) -> std::string_view;
auto check_returns(const statement_list& statements, const ir_declaration& function,
                   const scope_model& scopes, const parameter_referents& referents,
                   std::vector<diagnostic>& diagnostics) -> void;
auto check_returned_views(const check_input& input, std::vector<diagnostic>& diagnostics) -> void;
auto captures_into_function(const expression_text& tree, const expression& value,
                            const ir_declaration& function,
                            const std::vector<function_expression>& expressions,
                            const scope_model& scopes, scope_point at,
                            const parameter_referents& referents) -> bool;
auto check_escaping_captures(const statement_list& statements, const ir_declaration& function,
                             const ir_program& program, const scope_model& scopes,
                             const parameter_referents& referents,
                             std::vector<diagnostic>& diagnostics) -> void;
auto is_view_type(const type_id& type, const scope_model& scopes, scope_point point) -> bool;
auto check_temporary_lifetimes(const ir_program& program, const known_types& types,
                               std::vector<diagnostic>& diagnostics) -> void;

}  // namespace cppfrontier::safety_detail
