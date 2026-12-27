#pragma once

#include <cppfrontier/expression.hpp>
#include <cppfrontier/ir.hpp>

#include <algorithm>
#include <cstddef>
#include <map>
#include <optional>
#include <span>
#include <string>
#include <tuple>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "scope_model.hpp"

namespace cppfrontier {

class name_table;
struct name_resolution;

// A type this translation unit states for a value, and where its names are
// looked up.
struct known_type final {
    type_id type;
    scope_point point;
    // The function whose named return values the result struct `type`,
    // `f_ret`, holds, or null.
    const ir_declaration* returned_by = nullptr;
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
    // The call is `std::invoke(f, ...)` or `std::apply(f, t)` (`invoked_call`)
    // of the functions `f` names, whose arguments follow `f`, argument 1; the
    // elements of `t`, with `applies`, bind no known parameter.
    bool invokes = false;
    bool applies = false;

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

// The call of `f` that `call` of `text` at `point` makes when it is
// `std::invoke(f, xs...)`, `std::invoke_r<R>(f, xs...)` or
// `std::apply(f, t)`, also through a namespace alias of `std` (`in_std`):
// `f(xs...)` or `f(t)`, of the same tokens; else nullopt. `applies` is set
// for `std::apply`.
[[nodiscard]] auto invoked_call(const expression_text& text, const expression& call,
                                const scope_model& scopes, scope_point point,
                                bool* applies = nullptr) -> std::optional<expression>;

// What the declarations of this translation unit say about the types of
// values and the callees of calls. A type is known when it is written, other
// than `_`, or deduced from an initializer whose type is known: a literal
// without a user-defined suffix, `:T = v`, `x as T`, `T(...)` for a type of
// this translation unit, a call of
// a function of it with a written return type that its viable overloads
// share, where no function of Cpp1 code may be called, a name, qualified
// name or member of known type, its address `x&` or a raw pointer's pointee
// `p*`, or the smart pointer a Cpp2 allocation `unique.new<T>(...)` makes. An
// enumerator is of its `@enum` or `@flag_enum` type, and `main`'s `args` a
// `cpp2::args`. The result types of standard library functions and members
// are not known: a choice that depends on one is written into the generated
// Cpp1, for the Cpp1 compiler to make.
class known_types final {
public:
    // The names of text written in the source are those `names` holds; a
    // capture `x$` has the type of what it copies.
    known_types(const ir_program& program, const scope_model& scopes,
                const name_table* names = nullptr);

    [[nodiscard]] auto scopes() const -> const scope_model& { return scopes_; }
    // What the name at token `index` of `text` finds, not resolved through
    // using-declarations: by its binding where the text has one (see
    // `bound`), else lookup at `point`. A capture's `_N` finds its entry in
    // the function expression (`scope_model::declared_as`), the expression's
    // own copy.
    [[nodiscard]] auto name_at(const expression_text& text, std::size_t index,
                               scope_point point) const -> const scope_model::entry*;

    // The type of the local, parameter or member `value`.
    [[nodiscard]] auto type_of(const scope_model::entry& value) const -> std::optional<known_type>;
    // The type of the expression `node` of `text`, evaluated at `point`.
    [[nodiscard]] auto type_of(const expression_text& text, const expression& node,
                               scope_point point) const -> std::optional<known_type>;
    // The type of this translation unit that `type` names, not a pointer to
    // it, or null; null for a specialization of a template that a Cpp1 line
    // may specialize.
    [[nodiscard]] auto declared_type(const known_type& type) const -> const scope_model::entry*;
    // The pointer that a string literal without an interpolation, an array,
    // decays to, by the encoding prefix of its first token `literal`:
    // `*const char` for `"abc"`, `*const char8_t` for `u8"abc"`.
    [[nodiscard]] static auto string_literal_type(std::string_view literal) -> type_id;
    // The character type of a string or character literal's encoding prefix.
    [[nodiscard]] static auto character_type(std::string_view literal) -> std::string;
    // A fundamental, pointer or reference type, whose move is a copy.
    [[nodiscard]] static auto is_scalar(const known_type& type) -> bool;
    // Whether `type` is an `@enum` or `@flag_enum` type of this translation
    // unit, a number whose enumerators are of its type.
    [[nodiscard]] auto enumeration(const known_type& type) const -> bool;
    // Whether `type`, also through a type alias, is a type of this
    // translation unit that is a view: it has data members, bases or `@union`
    // alternatives, and each is a pointer, a reference, a standard view
    // (`is_standard_view`) or such a type, so a value of it refers to objects
    // and owns none.
    [[nodiscard]] auto view_class(const known_type& type) const -> bool;
    // Whether `type` is a standard string, container other than `std::array`
    // and `std::span` (also a flat container, a container adaptor or
    // `std::valarray`), string stream or buffer, smart pointer,
    // `std::function`, `std::any` or
    // `std::filesystem::path`: a class
    // that owns what it holds, never trivially copyable, which `in` passes by
    // reference.
    [[nodiscard]] static auto is_owning_standard(const type_id& type) -> bool;
    // Whether `type` is a standard mutex, condition variable, `std::thread`,
    // `std::jthread` or other immovable type but a `std::atomic`, or a
    // `std::array` of one or of a `std::atomic`, which has no copy assignment,
    // nor an assignment from a value other than a moved object of its type.
    [[nodiscard]] static auto is_unassignable_standard(const type_id& type) -> bool;
    // Whether `type` is a standard lock, `std::unique_lock`, `std::shared_lock`,
    // `std::lock_guard` or `std::scoped_lock`.
    [[nodiscard]] static auto is_standard_lock(const type_id& type) -> bool;
    // Whether `type` is a standard type that can be neither copied nor moved:
    // a mutex, condition variable, `std::atomic`, `std::atomic_flag`,
    // `std::once_flag`, `std::latch`, `std::barrier`, semaphore,
    // `std::seed_seq`, `std::random_device` or `std::stop_callback`, or a
    // `std::array` or `std::optional` of one.
    [[nodiscard]] static auto is_immovable_standard(const type_id& type) -> bool;
    // Whether `type` is `std::atomic<T>` or one of its aliases, `std::atomic_int`.
    [[nodiscard]] static auto is_standard_atomic(const type_id& type) -> bool;
    // Whether `type` is a standard view, `std::string_view` and its variants,
    // `std::span` or `std::reference_wrapper`, which refers to the object it
    // is made from.
    [[nodiscard]] static auto is_standard_view(const type_id& type) -> bool;
    // Whether `type` is a standard regular expression result or iterator,
    // `std::match_results`, `std::sub_match`, `std::regex_iterator`,
    // `std::regex_token_iterator` or an alias of one, as `std::smatch`, which
    // holds iterators into the string it searched.
    [[nodiscard]] static auto is_standard_match(const type_id& type) -> bool;
    // Whether `type` is a standard range view that a function may return
    // holding its arguments: `std::generator`, whose coroutine frame holds
    // them, `std::ranges::subrange` or a `std::ranges::X_view`.
    [[nodiscard]] static auto is_standard_range_view(const type_id& type) -> bool;
    // Whether `type` is a standard view, a regular expression result
    // (`is_standard_match`), a standard range view (`is_standard_range_view`)
    // or a standard class template with
    // one among its arguments, at any depth, as
    // `std::pair<std::string_view, int>` or `std::optional<std::span<int>>`.
    [[nodiscard]] static auto contains_standard_view(const type_id& type) -> bool;
    // The result type of a call of an object of type `callee`, a pointer to
    // a function, also only a result returned `by_value`, not `-> forward T`;
    // else none.
    [[nodiscard]] auto wrapped_result(const std::optional<known_type>& callee,
                                      bool by_value = false) const -> std::optional<known_type>;
    // The functions of this translation unit that the call `call` of `text`
    // at `point` may name, the constructors of `T` for `T(...)` or a typed
    // value `:T = ...`, or those and the assignments of `v`'s type for an
    // assignment `v = x`, and for an operator, as `v += x`, `a + b` or `a[i]`,
    // its operator functions (`operator_functions`). The receiver of `x.f()` binds `this` of a member
    // function `f` of the type of `x` when it has one, or else the first
    // parameter of a function `f` that unqualified lookup finds, which for `x`
    // of a type other than one declared here, a fundamental type or a pointer
    // may be `unseen_function` instead. With `spread`, the last argument
    // passes any number of arguments, as `t` of `std::apply(f, t)` does.
    [[nodiscard]] auto callees(const expression_text& text, const expression& call,
                               scope_point point, bool spread = false) const -> call_candidates;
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
        return cpp1_.no_return_functions;
    }
    // The member type `member` of a specialization; see the definition.
    [[nodiscard]] auto specialized(const known_type& member,
                                   std::span<const template_parameter> parameters,
                                   const type_name_component& written, scope_point point) const
        -> known_type;
    // The smart pointer that `call` allocates, `std::unique_ptr<T>` for
    // `new<T>(...)` and `unique.new<T>(...)` and `std::shared_ptr<T>` for
    // `shared.new<T>(...)`, also qualified by `cpp2::`, or none.
    [[nodiscard]] auto allocation(const expression_text& text, const expression& call,
                                  scope_point point) const -> std::optional<known_type>;

    struct initializer final {
        const parsed_expression* text = nullptr;
        scope_point point;
    };
    // The initializer that the type of `value`, declared without one, is
    // deduced from: a capture's, a statement parameter's or a local's.
    [[nodiscard]] auto initializer_of(const scope_model::entry& value) const
        -> std::optional<initializer>;

private:
    const scope_model& scopes_;
    const cpp1_model& cpp1_;
    const name_table* names_ = nullptr;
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
    // The initializers of statement parameters.
    std::unordered_map<const parameter*, initializer> initializers_;
    // The `@enum` and `@flag_enum` types.
    std::unordered_set<symbol_id> enumerations_;
    // The type declarations by symbol, and whether each is a view (`view_class`).
    std::unordered_map<symbol_id, const ir_declaration*> types_;
    mutable std::unordered_map<symbol_id, bool> view_classes_;
    // The `args` parameter of `main`, or null.
    const parameter* main_args_ = nullptr;
    // The captures `_N` of the function expressions, each with what it copies.
    std::unordered_map<const scope_model::entry*, initializer> captures_;

    // The type of `value`, which `type_of` reads while `value` is not
    // among `typing_`, the objects whose types are being found.
    [[nodiscard]] auto entry_type(const scope_model::entry& value) const
        -> std::optional<known_type>;
    [[nodiscard]] auto compute_type_of(const expression_text& text, const expression& node,
                                       scope_point point) const -> std::optional<known_type>;
    mutable chain<const scope_model::entry*> typing_;
    // How many times `type_of` found an object among `typing_`.
    mutable std::size_t cuts_ = 0;
    // The object that the name `node` of `text` at `point` finds whose type
    // it has, or null: a capture's copy, an object or a value template parameter.
    [[nodiscard]] auto named_value(const expression_text& text, const expression& node,
                                   scope_point point) const -> const scope_model::entry*;
    // The first link of the chain of whole copies, `y := x`, that ends at
    // `value`, or `value` when its initializer is no such copy, or null for
    // a cycle; remembered for each link.
    [[nodiscard]] auto copied_root(const scope_model::entry& value) const
        -> const scope_model::entry*;
    mutable std::unordered_map<const scope_model::entry*, const scope_model::entry*>
        copied_roots_;
    // The types `type_of` found for expressions during its outermost call,
    // which a call chain `a.f().g()` asks for many times at each depth.
    using memo_key = std::tuple<const expression_text*, const expression*, std::size_t,
                                std::size_t>;
    mutable std::map<memo_key, std::optional<known_type>> memo_;
    mutable int open_calls_ = 0;
    // The binding of the name `name` at token `index` of `text`, when the
    // text is written in the source and the name finds a declaration or is a
    // capture; else none, and the name is looked up where the text is.
    [[nodiscard]] auto bound(const expression_text& text, std::size_t index,
                             const std::string& name) const -> const name_resolution*;
    // What the name at token `index` of `text` finds at `point`, through
    // using-declarations and aliases: by its binding where the text has one.
    [[nodiscard]] auto found(const expression_text& text, std::size_t index,
                             const std::string& name, scope_point point) const
        -> const scope_model::entry*;
    // The functions the entries of an overload set declare or name.
    [[nodiscard]] auto functions_of(const std::vector<const scope_model::entry*>& set) const
        -> std::vector<const ir_declaration*>;
    // The namespaces that argument-dependent lookup searches for the
    // arguments of `call`, or none when an argument's type may be of any.
    [[nodiscard]] auto associated_namespaces(const expression_text& text, const expression& call,
                                             scope_point point) const
        -> std::optional<std::vector<std::size_t>>;
    // Whether the overload set `set` holds a using-declaration of a name not
    // declared here, which may name functions of Cpp1 code.
    [[nodiscard]] auto unseen_overloads(const std::vector<const scope_model::entry*>& set) const
        -> bool;
    // The functions an unqualified call `call` of `name` at `point` may call,
    // or with `ufcs`, those the fallback `f(x, args)` of `x.f(args)` may.
    [[nodiscard]] auto unqualified_functions(const expression_text& text, const expression& call,
                                             const std::string& name, scope_point point, bool ufcs = false) const
        -> call_candidates;
    // The functions an operator of `node` may call, viable for its operands:
    // the members of its operand's type, `operator()` of an object `f(x)`
    // and `operator[]` of `a[i]`, and the non-member operators that lookup
    // finds for `a + b`, `a += b` and `-a`. The operand binds argument 0.
    [[nodiscard]] auto operator_functions(const expression_text& text, const expression& node,
                                          scope_point point) const -> call_candidates;
    // The overloads a call's callee names, of any number of parameters.
    [[nodiscard]] auto callee_functions(const expression_text& text, const expression& call,
                                        scope_point point) const -> call_candidates;
};

}
