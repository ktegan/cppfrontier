#pragma once

#include <cppfrontier/expression.hpp>
#include <cppfrontier/ir.hpp>

#include <algorithm>
#include <cstddef>
#include <map>
#include <optional>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "scope_model.hpp"

namespace cppfrontier {

// A type this translation unit states for a value, and where its names are
// looked up.
struct known_type final {
    type_id type;
    scope_point point;
};

// The functions a call may name, each viable for its number of arguments.
// Argument 0 is the receiver: the object of a member or UFCS call `x.f()`,
// or the implicit `this` of an unqualified call of a member function;
// argument `n` is the call's `n`th argument.
struct call_candidates final {
    std::vector<const ir_declaration*> functions;
    // The call has an explicit receiver, `x.f()`.
    bool receiver = false;
    // The call may take a function that `functions` omits: a member of a
    // receiver's type or a base of Cpp1 code, an overload that a Cpp1 line
    // may declare, or one that a using-declaration or using-directive of
    // Cpp1 code's names adds.
    bool unseen_function = false;
    // A Cpp1 line or directive holds the function's name, so it may declare
    // an overload that `functions` omits.
    bool cpp1_named = false;
    // The functions are the constructors of a type, `T(...)`, whose `this`
    // no argument binds.
    bool constructs = false;
    // The type of a constructor call of one argument, and whether `functions`
    // omit its copy and move constructors and assignments, which an argument
    // that may be of that type may call.
    const scope_model::entry* constructed = nullptr;
    bool implicitly_copied = false;

    // The parameter of `function` that argument `argument` binds, or null.
    [[nodiscard]] auto parameter_for(const ir_declaration& function, std::size_t argument) const
        -> const parameter*;

    // Whether every candidate, and at least one, binds `argument` to a
    // parameter for which `test` holds; `functions` may omit an unseen member.
    template<class Test>
    [[nodiscard]] auto all_bind(std::size_t argument, const Test& test) const -> bool {
        if (functions.empty()) return false;
        for (const auto* function : functions) {
            const auto* found = parameter_for(*function, argument);
            if (found == nullptr || !test(*found)) return false;
        }
        return true;
    }

    // Whether every candidate, and at least one, binds an element of the
    // pack expansion `xs...` at `argument` to a parameter for which `test`
    // holds: one from that argument's on.
    template<class Test>
    [[nodiscard]] auto all_bind_spread(std::size_t argument, const Test& test) const -> bool {
        return !functions.empty() &&
            std::ranges::all_of(functions, [&](const ir_declaration* function) {
                for (auto next = argument;; ++next) {
                    const auto* found = parameter_for(*function, next);
                    if (found == nullptr) return false;
                    if (test(*found)) return true;
                    if (found->is_variadic) return false;
                }
            });
    }

    // Whether any candidate binds `argument` to a parameter for which `test` holds.
    template<class Test>
    [[nodiscard]] auto any_binds(std::size_t argument, const Test& test) const -> bool {
        return std::ranges::any_of(functions, [&](const ir_declaration* function) {
            const auto* found = parameter_for(*function, argument);
            return found != nullptr && test(*found);
        });
    }
};

// What the declarations of this translation unit say about the types of
// values and the callees of calls. A type is known when it is written, other
// than `_`, or deduced from an initializer whose type is known: a literal
// without a user-defined suffix, `:T = v`, `x as T`, `T(...)` for a type of
// this translation unit, a call of
// a function of it with a written return type that its viable overloads
// share, where no function of Cpp1 code may be called, or a name or member
// of known type. A range-for parameter has the element type of
// a range of type `std::C<T, ...>` for a standard container `C`, and a
// destructuring binding its template argument of a `std::pair` or `std::tuple`.
class known_types final {
public:
    known_types(const ir_program& program, const scope_model& scopes);

    [[nodiscard]] auto scopes() const -> const scope_model& { return scopes_; }

    // The type of the local, parameter or member `value`.
    [[nodiscard]] auto type_of(const scope_model::entry& value) const -> std::optional<known_type>;
    // The type of the expression `node` of `text`, evaluated at `point`.
    [[nodiscard]] auto type_of(const expression_text& text, const expression& node,
                               scope_point point) const -> std::optional<known_type>;
    // The type of this translation unit that `type` names, not a pointer to
    // it, or null; null for a specialization of a template that a Cpp1 line
    // may specialize.
    [[nodiscard]] auto declared_type(const known_type& type) const -> const scope_model::entry*;
    // A fundamental, pointer or reference type, whose move is a copy.
    [[nodiscard]] static auto is_scalar(const known_type& type) -> bool;
    // Whether `type` is a standard string, container other than `std::array`
    // and `std::span`, smart pointer, `std::function` or `std::any`: a class
    // that owns what it holds, never trivially copyable, which `in` passes by
    // reference.
    [[nodiscard]] static auto is_owning_standard(const type_id& type) -> bool;
    // Whether the expression `node` of `text` at `point` is visibly a range,
    // not an optional: a list `(a, b)`, a range `a ..< b` or `a ..= b`, or of
    // a standard container or string type.
    [[nodiscard]] auto is_range(const expression_text& text, const expression& node,
                                scope_point point) const -> bool;

    // The functions of this translation unit that the call `call` of `text`
    // at `point` may name, the constructors of `T` for `T(...)` or a typed
    // value `:T = ...`, or those and the assignments of `v`'s type for an
    // assignment `v = x`. The receiver of `x.f()` binds `this` of a member
    // function `f` of the type of `x` when it has one, or else the first
    // parameter of a function `f` that unqualified lookup finds, which for `x`
    // of a type other than one declared here, a fundamental type or a pointer
    // may be `unseen_function` instead.
    [[nodiscard]] auto callees(const expression_text& text, const expression& call,
                               scope_point point) const -> call_candidates;
    // The constructors of the type `type` names, for `T(...)`, `:T = ...` or
    // a declaration `v: T = ...` with `arguments` arguments, and with
    // `assigns` its assignments, for `v = x`; a type that is not declared
    // here may have constructors of Cpp1 code.
    [[nodiscard]] auto constructors(const known_type& type, std::size_t arguments,
                                    bool assigns = false) const -> call_candidates;
    // The functions of this translation unit that `found` names with the
    // declarations of its name in its scope, using-declarations included.
    [[nodiscard]] auto overloads(const scope_model::entry* found) const
        -> std::vector<const ir_declaration*>;
    // The functions the Cpp1 lines declare `[[noreturn]]`, by unqualified name.
    [[nodiscard]] auto no_return_functions() const -> const std::set<std::string, std::less<>>& {
        return no_return_functions_;
    }

private:
    struct initializer final {
        const parsed_expression* text = nullptr;
        scope_point point;
    };

    const scope_model& scopes_;
    const std::set<std::string, std::less<>>& cpp1_words_;
    const std::set<std::string, std::less<>>& no_return_functions_;
    // The functions by the scope they are declared in and their name.
    std::map<std::pair<std::size_t, std::string>, std::vector<const ir_declaration*>> functions_;
    // The functions of namespaces, by name, which argument-dependent lookup may find.
    std::map<std::string, std::vector<const ir_declaration*>, std::less<>> namespace_functions_;
    // The function expressions by name, and the one that initializes each
    // non-local object of a deduced type, `f := :(x: int) = ...`, by the
    // scope it is declared in and its name.
    std::map<std::string, const ir_declaration*, std::less<>> function_expressions_;
    std::map<std::pair<std::size_t, std::string>, const ir_declaration*> function_objects_;
    // The types whose copy and move constructors are not among their members:
    // Cpp1 declares them, or the copy constructor is deleted.
    std::unordered_set<symbol_id> uncopied_;
    // The initializers of statement parameters, and the ranges of range-for parameters.
    std::unordered_map<const parameter*, initializer> initializers_;
    std::unordered_map<const parameter*, initializer> ranges_;

    [[nodiscard]] auto type_of(const scope_model::entry& value, int depth) const
        -> std::optional<known_type>;
    [[nodiscard]] auto type_of(const expression_text& text, const expression& node,
                               scope_point point, int depth) const -> std::optional<known_type>;
    // The functions the entries of an overload set declare or name.
    [[nodiscard]] auto functions_of(const std::vector<const scope_model::entry*>& set) const
        -> std::vector<const ir_declaration*>;
    // The namespaces that argument-dependent lookup searches for the
    // arguments of `call`, or none when an argument's type may be of any.
    [[nodiscard]] auto associated_namespaces(const expression_text& text, const expression& call,
                                             scope_point point, int depth) const
        -> std::optional<std::vector<std::size_t>>;
    // Whether the overload set `set` holds a using-declaration of a name not
    // declared here, which may name functions of Cpp1 code.
    [[nodiscard]] auto unseen_overloads(const std::vector<const scope_model::entry*>& set) const
        -> bool;
    // The functions an unqualified call `call` of `name` at `point` may call.
    [[nodiscard]] auto unqualified_functions(const expression_text& text, const expression& call,
                                             const std::string& name, scope_point point,
                                             int depth) const -> call_candidates;
    // The functions an operator of `node` may call, viable for its operands:
    // the members of its operand's type, `operator()` of an object `f(x)`
    // and `operator[]` of `a[i]`, and the non-member operators that lookup
    // finds for `a + b` and `-a`. The operand binds argument 0.
    [[nodiscard]] auto operator_functions(const expression_text& text, const expression& node,
                                          scope_point point) const -> call_candidates;
    // The overloads a call's callee names, of any number of parameters.
    [[nodiscard]] auto callee_functions(const expression_text& text, const expression& call,
                                        scope_point point, int depth) const -> call_candidates;
};

}
