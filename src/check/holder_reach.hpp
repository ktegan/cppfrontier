#pragma once

#include "../flow/last_use.hpp"
#include "assignment_index.hpp"
#include "holder_types.hpp"
#include "known_callees.hpp"

#include <memory>
#include <optional>
#include <unordered_map>
#include <utility>
#include <vector>

namespace cppfrontier::safety_detail {

using flow::reachable_list;
using flow::referent;

// What each local or statement parameter refers to, directly by its
// initializer and the values assigned to it and through the others it refers
// to, with the names whose types decide whether it does.
class holder_reach final {
public:
    holder_reach(const ir_program& program, const scope_model& scopes,
                 const known_callees& callees, const holder_types& types,
                 const assignment_index& assignments)
        : program_{program}, scopes_{scopes}, callees_{callees}, holder_types_{types},
          assignments_{assignments} {}
    holder_reach(const holder_reach&) = delete;
    auto operator=(const holder_reach&) -> holder_reach& = delete;

    // The used referents reachable from `root` through the names its
    // referents mention, each mention once. Bindings that reach each other,
    // `v.push_back(b&)` where the call may also write `v` into `b`, form a
    // strongly connected component (Tarjan's algorithm, without recursion)
    // that shares one list, built once from their referents and the lists of
    // the names outside it they mention, so a chain of bindings that each
    // refer to the one before costs its length.
    auto reachable(const scope_entry& root) -> const reachable_list&;

    [[nodiscard]] auto taken_over(const scope_entry& decider) const -> const scope_entry*;

private:
    // The most sets of deciders an item reached keeps (`reachable`).
    static constexpr std::size_t max_decider_sets = 8;

    // The stand-in for `name` as a `referent::taker`, made once.
    [[nodiscard]] auto taker(const scope_entry& name) const -> const scope_entry*;

    // Whether `value` of `tree`, at `point`, names a local or parameter of
    // unknown type, which may be a smart pointer (`moves_ownership`).
    [[nodiscard]] auto may_move_ownership(const expression_text& tree, const expression& value,
                                          scope_point point) const -> const scope_entry*;

    // Whether `entry` may take over a smart pointer of unknown type: its
    // type is unknown or other than a pointer, a reference or a standard view.
    [[nodiscard]] auto unknown_takes(const scope_entry& entry) const -> bool;

    // A binding refers to its pattern test's subject, an `in`, `inout` or
    // `forward` statement parameter and a local or statement parameter whose
    // type is visibly a reference or a standard view, or whose initializer is
    // an iterator into a container (`iterates_elements`), to its initializer, and one whose
    // initializer takes an address to the operands of the `&`, so a mention of
    // it is also an unmoved use of the names the subject mentions. The
    // mentions there, each with whether it is such a use.
    auto referents(const scope_entry& binding) -> const std::vector<referent>&;

    // Whether `value` is a whole capture `x$` of a function expression,
    // which copies `x` into the closure, so the closure refers to what `x`
    // refers to but not to it.
    [[nodiscard]] static auto captured_whole(const mention& value) -> bool;

    // Whether `mentioned`, which names `target`, is the whole value `value`
    // made into, or into a part of, a value of type `made` that copies it:
    // `made` is `target`'s type (`same_type`, as for a local deduced from
    // it), its class type or a standard class template other
    // than a view with it as the argument the value goes into: a map's key
    // or mapped type by the value's position (`map_element`), else one of
    // its arguments when no other argument refers to objects
    // (`is_holder_type`), which the value might convert to instead. The
    // copy refers to what `target` refers to but not to it: `y: node = (x)`,
    // `y = x`, `v.push_back(x)` for a `std::vector<node>` `v`, `o = x` for a
    // `std::optional<node>` `o` and `m.emplace(k, x)` for a
    // `std::map<std::string, node>` `m`, but not `e = s` for a
    // `std::expected<std::string_view, std::string>` `e`.
    [[nodiscard]] auto copied_whole(const expression_text& tree, const expression& value,
                                    const mention& mentioned, const scope_entry* target,
                                    const std::optional<known_type>& made,
                                    bool same_type = false) const -> bool;

    // The template argument of a map that the argument `mentioned` of an
    // insertion into it is made into: 0 for its key, `m[k]`, `k` of
    // `m.emplace(k, v)`, `m.try_emplace(k, v)` or `m.insert_or_assign(k, v)`
    // and of their hinted `m.emplace_hint(h, k, v)` and
    // `m.insert_or_assign(h, k, v)`, and 1 for its mapped value `v` there.
    [[nodiscard]] static auto map_element(const expression_text& tree, const mention& mentioned)
        -> std::optional<std::size_t>;

    // Whether what a value makes, at `point`, may refer to `target`, which
    // it mentions as `mentioned`. Moving a number or pointer copies it, so
    // what is made from one refers to it only through its address, `x&`, or,
    // for a number, as an argument that a call may take by reference: not
    // as an operand of an operator that no operator function of this program
    // takes otherwise, nor as an argument that each candidate takes `in` or
    // `copy`. What a pointer points to is a referent of its own. Another
    // value that each candidate of a call takes `copy` or `move` as its own
    // type is copied or moved into the parameter, so what the call makes
    // refers to what it refers to but not to it. An enumeration of this
    // program is a number. With experiment `owning-last-use`, a standard
    // view is held as a number is, and `move x` is not held, since the
    // programmer asked for the move. A whole argument of
    // `std::format_to(out, f, args...)` or `std::format_to_n(out, n, f, args...)`
    // other than `out`, which the result refers to, is formatted, not held.
    [[nodiscard]] auto held(const mention& mentioned, const scope_entry* target,
                            scope_point point) const -> bool;

    // The initializer of the local or statement parameter `entry` that
    // `value` declares, with its point, when it takes an address, `x&`, also
    // in a capture `x&$`.
    [[nodiscard]] auto address_initializer(const statement& value,
                                           const scope_entry& entry) const
        -> std::pair<const parsed_expression*, scope_point>;

    // Whether `text` takes an address, `x&` or `std::addressof(x)`, also in a capture `x&$`.
    [[nodiscard]] auto takes_address(const parsed_expression& text) const -> bool;

    [[nodiscard]] auto find_address_initializer(const statement& value,
                                                const scope_entry& entry) const
        -> std::pair<const parsed_expression*, scope_point>;

    // The initializer of the local that `value` declares when its type is
    // visibly a reference or a standard view, or it observes smart pointers
    // (`observes`), or the initializer constructs
    // a standard view, holds a comprehension or names a local that holds an
    // address or a view (`copies_holder`), which refers to the objects the
    // initializer names.
    [[nodiscard]] auto reference_initializer(const statement& value,
                                             const scope_entry& entry) const
        -> const parsed_expression*;

    // Whether a value assigned to the local or statement parameter `entry`,
    // or to a part of it, refers to the objects it names, as its initializer
    // would: unless `entry` is known to own its data (`owning_local`) or the
    // value is a number or owns its data (`owning_result`).
    [[nodiscard]] auto refers_through(const assigned_value& assigned, const scope_entry& entry) const
        -> bool;

    // The `in`, `inout` or `forward` statement parameter of `block` that
    // `entry` declares, or one whose type is visibly a reference or a
    // standard view, that observes smart pointers (`observes`), or whose
    // initializer constructs a standard view, holds a
    // comprehension or names a local that holds an address or a view
    // (`copies_holder`), which refers to the objects its initializer names.
    [[nodiscard]] auto referring_parameter(const statement& block,
                                           const scope_entry& entry) const
        -> const initialized_parameter*;

    // The range `for` loop whose parameter `entry` is, when the parameter
    // refers to the range's elements: one not passed `copy`, or one whose type
    // is visibly a reference or a standard view.
    [[nodiscard]] auto referring_loop(const scope_entry& entry) const -> const statement*;

    [[nodiscard]] static auto owning_passing(passing_style passing) -> bool;

    // The binding `entry` made from names, when whether it refers to them is
    // for its type to decide (`cpp2::owns_data`), or null when it surely
    // does: its type is a reference, a pointer or a standard view, or it is
    // a function expression, whose captures may be addresses, or a
    // `std::make_format_args` result, which refers to its arguments.
    [[nodiscard]] auto decider(const scope_entry& entry) const -> const scope_entry*;

    // Whether the local or statement parameter `entry` is known to own its
    // data (experiment `owning-last-use`): its type, declared or deduced,
    // does (`owns_data`), or its deduced type's initializer is a call whose
    // result does (`owning_result`) or a function expression whose captures
    // all do, `:() = f(s$)` for a `std::string` `s`.
    [[nodiscard]] auto owning_local(const scope_entry& entry) const -> bool;

    // Whether `value` of `tree` is a function expression whose captures own
    // their data: each copies a value of a type that does (`owns_data`).
    [[nodiscard]] auto owning_closure(const expression_text& tree, const expression& value) const
        -> bool;

    // Whether `value`, at `point`, is a call whose result owns its data
    // (experiment `owning-last-use`): one of known type that does
    // (`owns_data`), or a member of an object of a standard type that
    // returns a size or a truth value, `v.size()`, `s.empty()` or
    // `m.contains(k)`, or of a string or string view `find`.
    [[nodiscard]] auto owning_result(const expression_text& tree, const expression& value,
                                     scope_point point) const -> bool;

    const ir_program& program_;
    const scope_model& scopes_;
    const known_callees& callees_;
    const holder_types& holder_types_;
    const assignment_index& assignments_;
    // The mentions of names that each binding refers to (`referents`).
    std::unordered_map<const scope_entry*, std::vector<referent>> referents_;
    // The stand-ins for names of unknown type put whole into a part
    // (`taker`), and the name each stands in for.
    mutable std::unordered_map<const scope_entry*, std::unique_ptr<scope_entry>> takers_;
    mutable std::unordered_map<const scope_entry*, const scope_entry*> taken_;
    // For each binding, its reachable list, shared by the bindings of a
    // strongly connected component.
    std::unordered_map<const scope_entry*, std::shared_ptr<const reachable_list>> reachable_;
    // The initializer of each local or statement parameter that takes an
    // address; see `address_initializer`.
    mutable std::unordered_map<const scope_entry*,
                               std::pair<const parsed_expression*, scope_point>> addresses_;
};

}  // namespace cppfrontier::safety_detail
