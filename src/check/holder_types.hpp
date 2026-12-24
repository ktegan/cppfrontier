#pragma once

#include "safety_detail.hpp"

#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

namespace cppfrontier::safety_detail {

// What the type of a value says of the objects it refers to or owns, for the
// last uses (`holder_sites`): the types lowering knows, `known_types`,
// without the assignments and calls that may change what a value holds.
class holder_types final {
public:
    holder_types(const ir_program& program, const scope_model& scopes, const known_types& types);

    // Whether the object `entry` is of a type known to be move-only: a type
    // of this program with a move constructor and no copy constructor,
    // `std::unique_ptr`, `std::move_only_function`, `std::thread`,
    // `std::jthread`, `std::future`, `std::promise` or `std::packaged_task`,
    // also through a type alias.
    [[nodiscard]] auto move_only(const scope_entry& entry) const -> bool;

    // The name `X` of `type`, at `point`, when it is `std::X` or a
    // specialization of it, also through an alias; else empty.
    [[nodiscard]] auto std_type_name(const type_id& type, scope_point point) const -> std::string;

    // Whether `type`, at `point`, is `std::atomic_ref<T>`, also through an alias.
    [[nodiscard]] auto is_atomic_ref(const type_id& type, scope_point point) const -> bool;

    // Whether `target` may be of type `constructed`: its type is unknown, that type
    // or a type with bases.
    [[nodiscard]] auto may_be_of(const scope_entry* target, const scope_entry& constructed) const
        -> bool;

    // Whether `first` and `second` name one class type, `const` aside.
    [[nodiscard]] auto same_class_type(const known_type& first, const known_type& second) const
        -> bool;

    // The type of `entry`, and of a type `decltype(p)` that of the local `p`.
    [[nodiscard]] auto declared_type_of(const scope_entry& entry) const
        -> std::optional<known_type>;

    // Whether the translator cannot see the type `type`, at `point`, other
    // than a pointer: a template parameter, a `decltype` or a type depending
    // on one, or a class neither of `std` nor declared here or by a Cpp1 line.
    [[nodiscard]] auto unseen_type(const type_id& type, scope_point point) const -> bool;

    // Whether `type`, at `point`, is a standard wrapper of any callable,
    // `std::function`, `std::move_only_function`, `std::copyable_function`
    // or `std::function_ref`, whose callable may hold what it is made from.
    [[nodiscard]] auto type_erased_callable(const type_id& type, scope_point point) const -> bool;

    // The class that Cpp1 lines declare of the type of `receiver` of `tree`,
    // at `point`, not a pointer.
    [[nodiscard]] auto receiver_cpp1_class(const expression_text& tree, const expression& receiver,
                                           scope_point point) const
        -> const cpp1_model::declaration*;

    // Whether `type` is a `decltype`, also through a type alias.
    [[nodiscard]] auto is_decltype(const type_id& type, scope_point point) const -> bool;

    // Whether a value of `type`, at `point`, may refer to objects, also
    // through a type alias: a pointer or a holder type (`is_holder_type`).
    [[nodiscard]] auto holder_result(const type_id& type, scope_point point) const -> bool;

    // Whether `type` is a `std::span` whose elements may be written,
    // `std::span<T>` or one whose arguments a call deduces, `std::span(v)`.
    [[nodiscard]] auto mutable_span(const std::optional<known_type>& type) const -> bool;

    // Whether `type`, at `point`, is a pointer or a `std::reference_wrapper`,
    // or a template with such a type among its arguments, `std::vector<*T>`;
    // with `wrappers`, a `std::reference_wrapper` or a template with one.
    [[nodiscard]] auto holds_pointers(const type_id& type, scope_point point,
                                      bool wrappers = false) const -> bool;

    // Whether the local or statement parameter `entry` is a `std::weak_ptr`
    // or a standard class template with one among its arguments, as
    // `std::vector<std::weak_ptr<T>>`, or a type of this program holding one
    // (`observes` of a type), which observes a smart pointer
    // initialized, assigned or inserted into it rather than taking it over.
    // So does one whose type is unknown or a template's parameter and whose
    // initializer observes as `observing_value` says, `h2 := relay(h);` for
    // `relay: <T> (x: T) -> T`.
    [[nodiscard]] auto observes(const scope_entry& entry) const -> bool;

    // Whether `type` is such a type, or a type of this program with a data
    // member, base or `@union` alternative of one, its template arguments
    // substituted (`known_types::specialized`), `hbox<decltype(w)>` for
    // `hbox: <T> type = { v: T; }`, a `decltype(w)` argument as the type
    // of `w`; also of a part of a local, `h.w`; and a standard class
    // template, or one Cpp1 lines declare, with one among its arguments,
    // `std::vector<hbox<std::weak_ptr<T>>>`.
    // A `decltype` of a local that observes does, `std::vector<decltype(g)>`
    // for `g := std::get<1>(t);`.
    // A type of this program reached again inside itself is followed only
    // with fewer types in its template arguments, as `hbox<std::weak_ptr<T>>`
    // inside `hbox<hbox<std::weak_ptr<T>>>`: neither a type that holds itself
    // nor one whose arguments grow, `A<std::vector<T>>` inside `A<T>`, is
    // followed again.
    [[nodiscard]] auto observes(const std::optional<known_type>& type) const -> bool;

    // Whether `type`, at `point`, refers to objects it does not own, so a
    // value of it refers to what it is made from: a standard view, a type of
    // this program with a data member or base that refers to objects
    // (`holder_members`), or a template with a pointer or such a type among
    // its arguments, `std::optional<*T>`, also through a type alias.
    [[nodiscard]] auto is_holder_type(const type_id& type, scope_point point) const -> bool;

    // Whether a value of the known type `type` owns all it holds: a result
    // struct `f_ret` whose named return values do, or as `owns_data` says.
    [[nodiscard]] auto owns_data(const known_type& type) const -> bool;

    // Whether a value of `type`, at `point`, owns all it holds, also through
    // a type alias: a fundamental type but `void`, which a smart pointer to
    // may point to anything; a standard string, container, smart
    // pointer but `std::weak_ptr`, `std::optional`, `std::variant`,
    // `std::tuple`, `std::pair`, `std::array` or `std::expected` whose type
    // arguments own theirs; `std::monostate`; a `std::chrono` duration or
    // time point; the runtime's `cpp2::taylor<R, dim>` of an `R`
    // that does; or a type of this program whose data members and bases do
    // (`owning_members`). A pointer, a reference, a view, a template
    // parameter or a type the translator cannot see may refer to objects.
    [[nodiscard]] auto owns_data(const type_id& type, scope_point point) const -> bool;

private:
    // `type`, or of a type `decltype(p)` the type of the local `p`.
    [[nodiscard]] auto undecltyped(known_type type) const -> known_type;

    // The class that Cpp1 lines declare named by `core`, at `point`, when no
    // declaration of this program has that name.
    [[nodiscard]] auto cpp1_class(const type_id& core, scope_point point) const
        -> const cpp1_model::declaration*;

    // The declarations that Cpp1 lines make of `name` at namespace scope, at `point`.
    [[nodiscard]] auto cpp1_declarations(std::string_view name, scope_point point) const
        -> std::vector<const cpp1_model::declaration*>;

    // Whether `type` is a `decltype` or names a template type parameter.
    [[nodiscard]] auto dependent_type(const type_id& type, scope_point point) const -> bool;

    [[nodiscard]] static auto is_weak_pointer(const type_id& type) -> bool;

    // A local, or a statement parameter, `(copy h2 := h)`, whose initializer
    // has a function expression that captures a local that observes,
    // `f := :() = h$.lock();`, observes too.
    [[nodiscard]] auto find_observes(const scope_entry& entry) const -> bool;

    // Whether `type` is a class of `std` named without template arguments,
    // as a class template whose arguments a call deduces, `std::tuple(0, w)`.
    [[nodiscard]] auto deduced_arguments(const known_type& type) const -> bool;

    // Whether `type` names a template's parameter, as a call of a function
    // template returns, `T`.
    [[nodiscard]] auto dependent(const known_type& type) const -> bool;

    // Whether `value` of `tree`, at `point`, in the initializer of `entry`,
    // is of a type that observes (`observes`), names a local that observes,
    // or, of unknown or dependent type, or of a class template whose
    // arguments it deduces, is a member of a value that does or a call,
    // also a braced one, `std::vector{w}`, with an argument that does, or of
    // a function whose deduced return type does (`returns_observing`).
    [[nodiscard]] auto observing_value(const expression_text& tree, const expression& node,
                                       scope_point point, const scope_entry& entry) const
        -> bool;

    // Whether the function `function`, whose return type is deduced, returns
    // a value that observes: a return statement's value, or its expression
    // body, of a type that does (`observes`), `std::weak_ptr(p)`.
    [[nodiscard]] auto returns_observing(const ir_declaration& function) const -> bool;

    // Whether `type` is `decltype(x)` for a local `x` that observes
    // (`observes`), whose type `undecltyped` did not find.
    [[nodiscard]] auto observing_decltype(const known_type& type) const -> bool;

    [[nodiscard]] auto observes(const std::optional<known_type>& type,
                                std::vector<std::pair<const scope_entry*, std::size_t>>& path) const -> bool;

    // Whether a data member or base of the type `type` of this program, or a
    // type it holds whole (a `@union`'s alternative), is a pointer, a
    // reference, of a holder type (`is_holder_type`) or a `decltype`, which
    // may be one.
    [[nodiscard]] auto holder_members(const scope_entry& type) const -> bool;

    // Whether the data members, held types and bases of the type `type` of
    // this program own all they hold (`owns_data`), and it has no virtual
    // function: a pointer to a polymorphic type may point to a derived object
    // that refers to more. A type that holds itself owns what its other
    // members do; an alias that `unaliased` does not resolve, as one of a
    // template's member, may name any type.
    [[nodiscard]] auto owning_members(const scope_entry& type) const -> bool;

    const ir_program& program_;
    const scope_model& scopes_;
    const known_types& types_;
    // The type declarations by symbol, also of the included `.h2` headers.
    std::unordered_map<symbol_id, const ir_declaration*> declared_types_;
    // Whether each type refers to objects; see `holder_members`.
    mutable std::unordered_map<const scope_model::entry*, bool> holder_types_;
    // Whether each type of this program owns its data; see `owning_members`.
    mutable std::unordered_map<const scope_model::entry*, bool> owning_types_;
    // Whether each binding observes (`observes`).
    mutable std::unordered_map<const scope_model::entry*, bool> observes_;
    // Whether each function of a deduced return type returns a value that
    // observes; see `returns_observing`.
    mutable std::unordered_map<const ir_declaration*, bool> observing_returns_;
};

}  // namespace cppfrontier::safety_detail
