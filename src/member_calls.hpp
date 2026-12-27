#pragma once

#include <cppfrontier/expression.hpp>
#include <cppfrontier/type.hpp>

#include <cstddef>
#include <cstdint>
#include <functional>
#include <string>
#include <string_view>
#include <vector>

#include "scope_model.hpp"

namespace cppfrontier {

// What a call `x.f(args)` of an unqualified `f` calls in Cpp1.
enum class call_kind : std::uint8_t {
    none,    // not such a call
    member,  // only a member `f` can be meant: `x.f(args)`
    ufcs,    // a member `f` if `x` has one, else `f(x, args)` (`CPP2_UFCS`)
    free,    // `x` visibly has no member `f`, so `f(x, args)`
};

// The receiver `x` of a call `x.f(args)`.
struct call_receiver final {
    enum class form : std::uint8_t {
        other,
        literal,
        this_object,
        that_object,
        // A name, through parentheses, a capture `x$` and dereferences `p*`.
        object,
        // A construction `T(...)` of a type declared here.
        constructed,
    };
    form kind = form::other;
    // For an object, what its name finds if known, and its type without
    // `const`, for a dereference the type it points to; for a construction,
    // the type.
    const scope_model::entry* entry = nullptr;
    const type_id* type = nullptr;
    // Where the names of a deduced `type` are looked up; else not valid, and
    // they are looked up where the object is declared.
    scope_point point;
};

// The number of operands of the fallback `f(x, args)` of a call `x.f(args)`,
// and how many of them are pack expansions `xs...`.
struct operand_count final {
    std::size_t count = 0;
    std::size_t expansions = 0;
    auto operator==(const operand_count&) const -> bool = default;
};

// The operands of the call `call`, `x.f(args)`, of `tokens`.
[[nodiscard]] auto ufcs_operands(const std::vector<expression_token>& tokens, const expression& call)
    -> operand_count;

// A call `x.f(args)` or `x.f<T>(args)`.
struct member_call_site final {
    std::string_view name;
    bool templated = false;
    call_receiver receiver;
    // Found only when the decision needs them.
    std::function<operand_count()> operands;
};

struct member_call final {
    call_kind kind = call_kind::none;
    // For `ufcs` and `free`, the function of an enclosing namespace, or of the
    // namespace of `x`'s type, that the member functions of an enclosing
    // type hide from the fallback `f(x, args)`, which calls none that has
    // `this` and names this one through a using-declaration: what lookup
    // finds, a using-declaration not resolved.
    const scope_model::entry* hidden = nullptr;
    // What unqualified lookup of `f` finds at the call, through a
    // using-declaration: what the fallback `f(x, args)` names.
    const scope_model::entry* function = nullptr;
    // For `ufcs` and `free`, the functions `f` of the traits in scope, which
    // the fallback names through using-declarations.
    std::vector<const scope_model::entry*> trait_functions;
    // The arguments of the generic trait that bounds the type of `x`, which
    // choose its implementation: `int` for an `x` of a type `T: Into<int>`.
    std::vector<std::string> trait_arguments;
    // Whether the call is of the only one of `trait_functions`, whose trait
    // bounds the type of `x`, even where `x` has a member `f`.
    bool is_bounded = false;
    // For `member`, whether a member function with `this` of the enclosing
    // type takes `x, args`, which `this.f(x, args)` calls.
    bool fits_this = false;
};

// Whether `value` is an object or parameter that no call can name: one of
// fundamental type or of a pointer to an object, or one a literal
// initializes, `f := 3`.
[[nodiscard]] auto visibly_not_callable(const scope_model::entry& value) -> bool;

// Whether the fallback `f(x, args)` of a UFCS call at `point`, of
// `operands`, may call none of the
// functions `found` that lookup of `f` finds: they are member functions of an
// enclosing type, and those without `this` do not take the operands. One with
// `this` is called only as `this.f(x, args)`. Cpp1 lookup skips a dependent
// base, so its members hide nothing.
[[nodiscard]] auto finds_only_this_members(const scope_model::entry& found, operand_count operands,
                                           const scope_model& scopes, scope_point point) -> bool;

// What the call `site` at `point` calls. `x.f(args)` calls a member `f` if
// there is one, else `f(x, args)`. Only the member can be meant when `f`
// finds an object whose initializer this is (#550, #863, #864), or a local
// of a function outside the enclosing function expression, which cannot
// name it, or an object or parameter no call can name, or when `f<T>` names
// an object, which is not a template (#889), or when `f` finds only member
// functions with `this` (`finds_only_this_members`) that hide no function;
// unless a trait in scope has a function `f`. Only `f(x, args)` can be meant when `x` visibly has no
// member `f`: a literal, an object of fundamental type, or one of a type
// declared here without bases and without such a member, or `this` or
// `that` in one.
[[nodiscard]] auto decide_member_call(const member_call_site& site, const scope_model& scopes,
                                      scope_point point) -> member_call;

// What lookup of `name` finds, unresolved, in the namespace of the type
// `declared`, through aliases, or of its outermost enclosing type for a
// nested type, looked up at `point`: the function `f` that argument-dependent
// lookup finds for `f(x)` of an `x` of that type; null if that is no function.
[[nodiscard]] auto namespace_function(const scope_model::entry& declared, std::string_view name,
                                      const scope_model& scopes, scope_point point)
    -> const scope_model::entry*;

// The functions a fallback `f(x, args)` names through using-declarations.
[[nodiscard]] auto fallback_functions(const member_call& call, const scope_model& scopes)
    -> std::vector<const scope_model::entry*>;

// The qualified name of such a function, as the fallback's using-declaration names it.
[[nodiscard]] auto hidden_function_name(const scope_model::entry& hidden,
                                        const scope_model& scopes) -> std::string;

}
