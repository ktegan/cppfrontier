#pragma once

#include <cppfrontier/ir.hpp>
#include <cppfrontier/source.hpp>
#include <cppfrontier/token.hpp>

#include <functional>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "declaration_bindings.hpp"
#include "scope_model.hpp"

// The function expressions of a program and what they capture, for lowering.

namespace cppfrontier {

// The function expressions of a program, which are rendered where they are
// used, not as declarations: the function that encloses each, and which
// capture `this` or nothing.
class function_expression_index final {
public:
    // `source_tokens` are the tokens of the source by position.
    function_expression_index(const ir_program& input, const scope_model& scopes,
                              const name_table& names,
                              const std::vector<const token*>& source_tokens);
    function_expression_index(const function_expression_index&) = delete;
    auto operator=(const function_expression_index&) -> function_expression_index& = delete;

    // The declarations standing in for the function expressions.
    [[nodiscard]] auto lambdas() const -> const std::vector<const ir_declaration*>& { return lambdas_; }
    // The function expressions without captures that do not capture `this`.
    [[nodiscard]] auto capture_free() const -> const std::set<std::string, std::less<>>& {
        return capture_free_;
    }
    // The first declaration of the function expression `name`, or null.
    [[nodiscard]] auto named(std::string_view name) const -> const ir_declaration*;
    // Whether a lambda is outside function bodies, directly or in the bodies of
    // other lambdas.
    [[nodiscard]] auto outside_function_bodies(const ir_declaration& lambda) const -> bool;
    // Where a function expression is, and what it captures.
    struct place final {
        const ir_declaration* lambda = nullptr;
        const function_expression* expression = nullptr;
        // The written function or lambda most nearly enclosing it, or null.
        const ir_declaration* enclosing = nullptr;
        // Whether it is in an `unsafe` block.
        bool is_unsafe = false;
        // Whether its captures are outside any function body, or in a default argument.
        bool is_nonlocal = false;
        bool captures_this = false;
    };
    // The place of the function expression `name`, if it is one.
    [[nodiscard]] auto find(std::string_view name) const -> std::optional<place>;

private:
    // The written function or lambda most nearly enclosing `lambda`, or null.
    [[nodiscard]] auto enclosing_function(const ir_declaration& lambda) const -> const ir_declaration*;
    [[nodiscard]] auto in_default_argument(const ir_declaration& lambda) const -> bool;
    // A lambda in a member function with `this`, directly or in other
    // lambdas, captures `this`; a default argument cannot.
    [[nodiscard]] auto in_member_with_this(const ir_declaration& lambda) const -> bool;
    // Whether every base of `type`, and of its bases, is a type declared here,
    // whose members lookup finds.
    [[nodiscard]] auto bases_known(const scope_model::entry& type) const -> bool;
    // A lambda in a member function with `this` captures `this` when its text,
    // its interpolations and the captures of the lambdas nested in it
    // included, names `this`, a non-static data member or member function of
    // a type, or a name that a base not declared here may declare, outside an
    // unevaluated operand. A name after `.` that is not called, or that the
    // call makes a member call, names a member of that object. Its own
    // captures are evaluated outside it, and its text has none.
    // Whether a function expression in a member function with `this` needs
    // `this`: a name in it binds to a member with `this`, or a called name
    // after `.` makes a UFCS call whose fallback `f(x, args)` names one.
    [[nodiscard]] auto captures_this(const ir_declaration& lambda) const -> bool;

    const ir_program& input_;
    const scope_model& scopes_;
    const name_table& names_;
    const std::vector<const token*>& source_tokens_;
    std::vector<const ir_declaration*> lambdas_;
    std::set<std::string, std::less<>> capture_free_;
    // The first lambda of each name.
    std::unordered_map<std::string_view, const ir_declaration*> lambdas_named_;
    // The written function or lambda most nearly enclosing each lambda; a
    // generated member spans its whole type.
    std::unordered_map<const ir_declaration*, const ir_declaration*> innermost_enclosing_;
    std::vector<source_span> unsafe_blocks_;
};

}
