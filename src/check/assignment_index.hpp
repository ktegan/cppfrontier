#pragma once

#include "holder_types.hpp"
#include "known_callees.hpp"
#include "program_texts.hpp"

#include "../chain.hpp"

#include <functional>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace cppfrontier::safety_detail {

// The value of an assignment `x = value;` to a local or statement
// parameter, or with `part`, to a member or element of one or an
// argument that inserts into it (`index_insertions`), or with `out`, an
// argument of a call that passes it `out` (`index_out_arguments`).
struct assigned_value final {
    const expression_text* tree;
    const expression* value;
    scope_point point;
    bool part;
    bool out = false;
    // A part whose type refers to objects, as a view does.
    bool referring_part = false;
    // A part that observes a smart pointer given it (`observes`), `h.w`
    // for a member `w: std::weak_ptr<T>`.
    bool observing_part = false;
    // The part the value is made into, `h.m` or `h.items` for
    // `h.items.push_back(s)`, whose type `copied_whole` checks; null for
    // the whole local.
    const expression* into = nullptr;
};

// The values assigned to each local or statement parameter of a program, to
// its parts and through the pointers it holds, for the last uses
// (`holder_sites`). Built once: a later assignment to a pointee or through an
// alias is indexed after the others, which find them.
class assignment_index final {
public:
    assignment_index(const ir_program& program, const scope_model& scopes,
                     const known_callees& callees, const holder_types& types);
    assignment_index(const assignment_index&) = delete;
    auto operator=(const assignment_index&) -> assignment_index& = delete;

    // The values assigned to `entry` or a part of it.
    [[nodiscard]] auto of(const scope_entry& entry) const -> std::span<const assigned_value>;

    // Whether `value`, at `point`, is the name of a `std::unique_ptr` or
    // `std::shared_ptr`, which a container or part it is inserted into or
    // assigned to takes over with the object it owns, so what it is put in
    // does not refer to it: `nodes.push_back(n)`; with `unique_only`, of a
    // `std::unique_ptr`.
    [[nodiscard]] auto moves_ownership(const expression_text& tree, const expression& value,
                                       scope_point point, bool unique_only = false) const -> bool;

    // Whether `call` of `tree`, at `point`, `f(...)` or the UFCS call
    // `x.f(...)`, may call a function that Cpp1 lines declare whose
    // parameter for argument `argument` is a non-const lvalue reference,
    // which may be written through, as an `inout` one may: a member function
    // `f` of the Cpp1 class of `x` (`receiver_cpp1_class`), whose parameters
    // follow the receiver, or one that lookup finds. With `every`, whether
    // every member function `f` of that class, or when it has none every
    // declaration that lookup finds, and at least one, is such a function.
    [[nodiscard]] auto cpp1_call_writes(const expression_text& tree, const expression& call,
                                        std::size_t argument, scope_point point,
                                        bool every = false) const -> bool;

    // The name `f` of a call `std::f(...)` of `tree`, at `point`, also
    // through a namespace alias of `std` (`in_std`); else empty.
    [[nodiscard]] auto std_function_name(const expression_text& tree, const expression& node,
                                         scope_point point) const -> std::string;

    // Whether `node` of `tree`, at `point`, is a binder,
    // `std::bind_front(f, ...)`, `std::bind_back(f, ...)` or
    // `std::bind(f, ...)`, which holds its bound arguments.
    [[nodiscard]] auto binder_call(const expression_text& tree, const expression& node,
                                   scope_point point) const -> bool;

private:
    // A capture of a function expression, `v&$` or `s$`, the object it gives
    // the function, `v` or `s`, and the local it gives access to
    // (`captured_locals`).
    struct closure_capture final {
        const expression_text* tree;
        const expression* value;
        scope_point point;
        const scope_entry* owner;
        // The token of the capture's mention in the text it was found in.
        std::size_t at = 0;
    };

    // What the local `entry` holds pointers to (`element_pointees`) directly,
    // and the other locals whose pointees it holds too.
    struct element_sources final {
        std::vector<const scope_entry*> pointees;
        std::vector<const scope_entry*> holders;
    };

    // Indexes `whole` of `tree`, at `point`, when it is an assignment `v = x`
    // or a compound assignment `v += x`, also `std::tie(a, b) = x`.
    auto index_assignment(const expression_text& tree, const expression& whole,
                          scope_point point) -> void;

    // Whether `value` names a local of unknown type whose initializer, or
    // that of the local it is a copy of (`copied_local`), is a call.
    [[nodiscard]] auto made_by_call(const expression_text& tree, const expression& value,
                                    scope_point point) const -> bool;

    // Calls `visit(text, point)` with each expression text of the statements
    // of the function bodies of `program`, each body once, which outlive the
    // finder: as `visit_texts` does, without the texts it makes, which hold
    // no local.
    template<class Visit>
    auto visit_statement_texts(const ir_program& program, const Visit& visit) const -> void;

    // Indexes as values assigned to a local that a call passes `out`, as in
    // `head(s, out view)`, or `inout` when it is a pointer or of a referring
    // type, the call's other arguments and its receiver. An operator, `h << s`
    // or `h[s]`, is such a call when an operator function of this program
    // takes the local `inout`, and its other operands are the arguments. A
    // receiver that is a part of a local (`part_owner`), `b.inner.add(s)`,
    // `up*.add(s)` or `p*.add(s)` for `p := b&;`, is such a part of it.
    auto index_out_arguments(const ir_program& program) -> void;

    // Indexes each call `std::apply(f, std::tie(a, b))` in `tree`, at
    // `point`, as the call `f(a, b)` for writes: an element of the tie that
    // a candidate of `f` may write through (`writes_through`), or with
    // experiment `owning-last-use` one not known to own its data that an
    // unseen function may take, is a local or a part of one assigned the
    // tie's other elements.
    auto index_applied_ties(const expression_text& tree, scope_point point) -> void;

    // Indexes the other arguments and receiver of each call in `tree`, at
    // `point`, that passes a part of a local, as its receiver or an
    // argument, `b.inner.add(s)`, `set(b.v, s)` or `get(s, out b.v)`, as
    // values assigned to a part of the local when it passes that part `out`
    // or a candidate may take it `inout` (also an unseen one, for a receiver
    // reached through a held pointer), as `index_out_arguments` does for a
    // whole local, or an iterator into it, `std::ranges::copy(words,
    // views.begin())`.
    auto index_part_receivers(const expression_text& tree, scope_point point) -> void;

    // Whether `call` is `std::regex_search(...)` or `std::regex_match(...)`,
    // which set a `std::match_results` argument to refer into the string.
    [[nodiscard]] static auto sets_match(const expression_text& tree, const expression& call)
        -> bool;

    // Whether `call` is `std::swap(a, b)`, `std::ranges::swap(a, b)`,
    // `std::exchange(a, b)` or a member call `a.swap(b)`, which set an
    // argument from the others.
    [[nodiscard]] static auto swaps(const expression_text& tree, const expression& call) -> bool;

    // The call in `node` that passes the name at `token` as an `out` argument.
    [[nodiscard]] static auto out_call(const expression_text& tree, const expression& node,
                                       std::size_t token) -> const expression*;

    // The argument of `node`, at `point`, when it is a call of
    // `std::<function>` with an index or type, `std::get<1>(x)` or
    // `std::get_if<T>(x&)`, also through a namespace alias of `std` (`in_std`).
    [[nodiscard]] auto std_element_argument(const expression_text& tree, const expression& node,
                                            scope_point point, std::string_view function) const
        -> const expression*;

    // The object of `node`, at `point`, when it is a call of a member that
    // names an element, `x.at(i)`, `x.front()`, `x.back()` or `x.value()`, or
    // returns the element it inserts, `x.emplace_back()` or
    // `x.emplace_front()`, or of `std::get` with an index or type
    // (`std_element_argument`).
    [[nodiscard]] auto element_call_object(const expression_text& tree, const expression& node,
                                           scope_point point) const -> const expression*;

    // Whether `function` returns a reference, as `-> forward T` does.
    [[nodiscard]] auto returns_reference(const ir_declaration& function) const -> bool;

    // Whether `call` of `tree`, at `point`, calls through a local of function
    // pointer type whose parameter for argument `argument` may be written
    // through, `fp(b, s)` for `fp: *(inout b: box, s: std::string) -> void`.
    [[nodiscard]] auto pointer_call_writes(const expression_text& tree, const expression& call,
                                           std::size_t argument, scope_point point) const
        -> bool;

    // The object `o` of a member call `o.f(...)`, of `tree` at `point`, of
    // a function of this program that returns a reference, `-> forward T`,
    // which may be `o` or a part of it, as a builder's
    // `add: (inout this, s: std::string_view) -> forward builder` returns
    // `this`; or of a call `f(o, ...)` of such a function, the first argument
    // that a candidate may write through (`writes_through`), as
    // `elem: (inout v: std::vector<T>) -> forward T = v[0];` returns a part
    // of `v`; else null.
    [[nodiscard]] auto forwarded_object(const expression_text& tree, const expression& node,
                                        scope_point point) const -> const expression*;

    // The local or statement parameter that `value` of `tree`, at `point`, is
    // a part of, possibly through members, elements, the object a smart
    // pointer owns, a local pointer or iterator to it (`pointed_local`) and
    // a reference a member returns (`forwarded_object`), `x.m[i].at(j)`,
    // `p*.m`, `x.begin()*`, `std::get_if<0>(x&)*` or `b.add(s)`, or that it
    // names; else null.
    [[nodiscard]] auto part_owner(const expression_text& tree, const expression& value,
                                  scope_point point) const -> const scope_entry*;

    // Whether `value` of `tree`, at `point`, is of a known `std::optional` or
    // `std::expected` type, whose value it holds.
    [[nodiscard]] auto holds_value(const expression_text& tree, const expression& value,
                                   scope_point point) const -> bool;

    // The local that the local `entry` is a copy of, through copies, as its
    // whole initializer names it, `q := p;` or `q: P = p;`; else null.
    [[nodiscard]] auto copied_local(const scope_entry& entry) const -> const scope_entry*;

    // The name `r` of a call `r.get()` of `tree`, which a local
    // `std::reference_wrapper` answers with the object it refers to; else null.
    [[nodiscard]] static auto wrapper_get_object(const expression_text& tree,
                                                 const expression& node) -> const expression*;

    // The local that the local `std::reference_wrapper` `entry` refers to a
    // part of, as its whole initializer is `std::ref(v)` or `std::cref(v)`,
    // also through a namespace alias of `std` (`in_std`), or it is declared
    // `r: std::reference_wrapper<T> = v;`, or a copy of such a local,
    // `r2 := r;`; else null.
    [[nodiscard]] auto wrapped_local(const scope_entry& entry) const -> const scope_entry*;

    // `followed`: the copies being followed, of which one that copies itself
    // through others is null.
    [[nodiscard]] auto wrapped_local(const scope_entry& entry, chain<const scope_entry*>& followed) const
        -> const scope_entry*;

    // Whether the local `entry` is a `std::span` whose elements may be
    // written, `sp: std::span<T> = v;`, `sp := std::span(v);` or
    // `sp := std::span(v).first(2);`.
    [[nodiscard]] auto mutable_span(const scope_entry& entry) const -> bool;

    // What the initializer `value` of `tree` of a `std::span` local views:
    // `v` of `v`, `std::span(v)`, `std::span<T>(v.data(), n)` or
    // `std::span(v).first(2)`.
    [[nodiscard]] static auto spanned_object(const expression_text& tree, const expression& node)
        -> const expression*;

    // The local that the local pointer or iterator `entry` points to a part
    // of, as its whole initializer takes the address of one, `p := v.m&;` or
    // `p := std::get_if<0>(v&);`, or is an iterator into one
    // (`iterated_object`), `it := v.begin();`, or is a `std::span` of
    // elements it may write made from one (`spanned_object`), `sp := std::span(v);`,
    // or that a local `std::reference_wrapper` refers to (`wrapped_local`),
    // also through copies (`copied_local`), `q := p;`; else null.
    [[nodiscard]] auto pointed_local(const scope_entry& entry) const -> const scope_entry*;

    // The argument `x` of a call `std::ref(x)` or `std::cref(x)` of `tree`,
    // at `point`, also through a namespace alias of `std` (`in_std`); else null.
    [[nodiscard]] auto ref_argument(const expression_text& tree, const expression& node,
                                    scope_point point) const -> const expression*;

    // The local that holds the pointer, iterator or `std::reference_wrapper`
    // `pointer` of `tree`, at `point`: the range `c` of a range `for`
    // parameter, `p` of `for c do (p)`, a local it names, or the local it is
    // a part of, `c[i]`, `h.p` or `c.begin()*`, or the local `o` whose value
    // `o.value_or(d)` copies (`value_or_object`); else null.
    [[nodiscard]] auto pointer_holder(const expression_text& tree, const expression& pointer,
                                      scope_point point) const -> const scope_entry*;

    // The local that holds the pointer or `std::reference_wrapper` through
    // which `value` of `tree`, at `point`, is reached, possibly through
    // members and elements (`pointer_holder`): `c` of `c[i]*`,
    // `c.front().get().m`, `c.begin()**` or `p*` for `for c do (p)`, and `p`
    // of `p*`; else null.
    [[nodiscard]] auto element_holder(const expression_text& tree, const expression& value,
                                      scope_point point) const -> const scope_entry*;

    // The object `o` of a call `o.value_or(d)` of `tree`, at `point`, of a
    // `std::optional` or `std::expected` (`holds_value`), whose result is a
    // copy of its value; else null.
    [[nodiscard]] auto value_or_object(const expression_text& tree, const expression& node,
                                       scope_point point) const -> const expression*;

    // The locals that the pointers, smart pointers or `std::reference_wrapper`s
    // that the local `entry` holds may point to or refer to a part of: for
    // each element of its initializer and of each value assigned or inserted
    // into it, also each argument of a construction or call that makes one,
    // `T(1, x&)`, `:T = (1, x&)` or `std::make_optional(x&)`, the local of an
    // address `x&` or of `std::ref(x)`; for a local
    // `x` it names, what `x` points to (`pointed_local`) or holds pointers
    // to, and `x` itself when `x` is a smart pointer, which shares its
    // object, or when `entry` holds `std::reference_wrapper`s, which `x`
    // converts to; and for a part of a local, `c[i]`, what that local holds
    // pointers to. Locals that hold each other's pointers, `v = w; w = v;`,
    // form a strongly connected component (Tarjan's algorithm, without
    // recursion), and each holds what any of them points to.
    [[nodiscard]] auto element_pointees(const scope_entry& entry) const
        -> const std::vector<const scope_entry*>&;

    [[nodiscard]] auto element_sources_of(const scope_entry& entry) const -> element_sources;

    // The local that the `inout` or `forward` statement parameter or range
    // `for` parameter `entry` names a part of: the one its initializer, or
    // the loop's range, is a part of (`part_owner`); else null.
    [[nodiscard]] auto aliased_local(const scope_entry& entry) const -> const scope_entry*;

    // The captures of the initializer of the local `entry`, with the locals
    // they give its function expressions access to: a part of one whose
    // address a capture takes, `v&$` or `v.m&$`, or one that a captured local
    // pointer points to (`pointed_local`), `p$` for `p := v&;`, and the
    // bound arguments of a binder (`bound_captures`). A local initialized by
    // a whole local, `h := g;`, has that local's.
    [[nodiscard]] auto captured_locals(const scope_entry& entry) const -> std::vector<closure_capture>;

    // `followed`: the whole locals being followed, of which one that leads
    // back to itself has none.
    [[nodiscard]] auto captured_locals(const scope_entry& entry, chain<const scope_entry*>& followed) const
        -> std::vector<closure_capture>;

    // Adds to `result` the bound arguments of `node` of `tree`, at `point`,
    // when it is a binder (`binder_call`), as captures: `std::ref(v)` gives
    // the function access to `v`, other than `self`, as `v&$` does.
    auto bound_captures(const expression_text& tree, const expression& node, scope_point point,
                        const scope_entry* self, std::vector<closure_capture>& result) const
        -> void;

    // The captures of the function expressions in the tokens [`tokens.first`,
    // `tokens.second`) of `tree`, at `point`, with the locals they give
    // access to (`captured_locals`), other than `self`.
    [[nodiscard]] auto closure_captures(const expression_text& tree,
                                        std::pair<std::size_t, std::size_t> tokens,
                                        scope_point point, const scope_entry* self) const
        -> std::vector<closure_capture>;

    // Indexes the arguments of each call of a local whose captures give its
    // function expressions access to other locals (`captured_locals`),
    // `g(s)` for `g := :(x) = v&$*.push_back(x);`, or of a binder
    // (`bound_captures`), and its other captures,
    // `g()` for `g := :() = v&$*.push_back(s&$*);`, as values inserted into
    // those locals, and through the pointers they hold, which the function
    // may store them in.
    auto index_closure_calls(const ir_program& program) -> void;

    // Records `value` as assigned to `owner`, and through the pointers that
    // `holder` holds (`element_holder`), when not null.
    auto assign(const scope_entry* owner, const scope_entry* holder, const assigned_value& value)
        -> void;

    // Indexes the values assigned through the pointers or
    // `std::reference_wrapper`s a local holds as assigned to a part of each
    // local they may point to (`element_pointees`): after
    // `v.push_back(b&); v[0]*.add(s);` or `for v do (p) p*.add(s);`, a later
    // mention of `b` keeps `s`.
    auto index_element_writes() -> void;

    // Indexes a value assigned to a statement or loop parameter that names a
    // part of a local (`aliased_local`) as assigned to a part of that local
    // too: after `(inout r := v) r.push_back(s);` or
    // `for v do (inout x) x = s;`, a later mention of `v` keeps `s`.
    auto index_aliases() -> void;

    // Indexes as values assigned to a part of a local container the
    // subscripts of each subscript of a part of it in a statement, `m[k]`,
    // as a map's `operator[]` inserts its key: `n := counts[w];`,
    // `m[s] = 1;` or `m[s]++;`. A subscript of a value known to be a
    // pointer, a number or a standard type other than `std::map` or
    // `std::unordered_map` inserts nothing.
    auto index_subscripts(const ir_program& program) -> void;

    // Indexes as values assigned to a part of a local container the
    // arguments of each call in a statement that inserts into it, or into a
    // part of it, by a standard inserting member,
    // `c.push_back(std::string_view(s))`, `q.push(s)`, `a.fill(s)` or
    // `h.items.push_back(s)`, also with template arguments, `v.emplace<1>(s)`,
    // which make it refer as a holder type does when one is a holder type,
    // `a.emplace<std::string_view>(s)`, and in a condition,
    // `while !a.compare_exchange_weak(e, p) {}`.
    auto index_insertions(const ir_program& program) -> void;

    const ir_program& program_;
    const scope_model& scopes_;
    const known_callees& callees_;
    const holder_types& holder_types_;
    // The names of the functions of this program, also of the included `.h2`
    // headers, that return a reference (`forwarded_object`).
    std::set<std::string, std::less<>> reference_returns_;
    std::unordered_map<const scope_entry*, std::vector<assigned_value>> assignments_;
    // The values assigned through the pointers each local holds
    // (`element_holder`), which `index_element_writes` assigns to what they
    // point to.
    std::unordered_map<const scope_entry*, std::vector<assigned_value>> element_writes_;
    // The locals the pointers each local holds point to (`element_pointees`).
    mutable std::unordered_map<const scope_entry*, std::vector<const scope_entry*>> element_pointees_;
    // The `captured_locals` of each local given as an argument.
    std::unordered_map<const scope_entry*, std::vector<closure_capture>> local_captures_;
};

}  // namespace cppfrontier::safety_detail
