#pragma once

#include <cppfrontier/diagnostic.hpp>

#include <cppfrontier/lowered.hpp>

#include <algorithm>
#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

// What the C++ compiler knows about a Cpp2 program, keyed by Cpp2 node and
// instantiation. Checks read it without depending on the compiler.

namespace cppfrontier {

class facts;

using type_ref = std::uint32_t;
using decl_ref = std::uint32_t;
// An instantiation of a template, or the pattern.
using context_id = std::uint32_t;
// The template pattern, or code that is not in a template.
inline constexpr context_id pattern_context = 0;

// A parameter's passing; a Cpp1 parameter's is read from its C++ type.
enum class passing : std::uint8_t { in, inout, out, move, forward, copy };
enum class value_category : std::uint8_t { lvalue, xvalue, prvalue };
// Whether a type owns what it refers to, from gsl attributes, its fields, or a known view.
enum class ownership : std::uint8_t { owner, pointer, value, unknown };

// P1179's categories of a class (§2.1): an owner of data that borrows refer
// into, a pointer, a borrow of another object's data, or a value marked
// `cpp2::value`, which is neither.
enum class gsl_category : std::uint8_t { none, owner, pointer, value };

// What a non-const use through a function does to the borrows of what its
// object owns, by its marking: nothing (`gsl::lifetime_const`), only those
// of positions in it (`cpp2::lifetime_const("addresses")`), all but those of
// what handles among it own, since it may move what it owns but ends none of
// it (`cpp2::lifetime_const("handles")`), or all of them, even for a const
// member or one whose body changes no structure (`cpp2::invalidates`).
enum class invalidation : std::uint8_t { derived, none, positions, moves, all };

// What a result that borrows its object's contents borrows, by its
// function's `cpp2::result` marking: positions in them, their elements'
// addresses, or nothing; or as its type says, a reference's or pointer's an
// address and another's a position.
enum class result_borrow : std::uint8_t { derived, positions, addresses, nothing };

struct type_info final {
    // The type's spelling in Cpp2 and in Cpp1.
    std::string cpp2;
    std::string cpp1;
    bool dependent = false;
    bool scalar = false;
    bool integral = false;
    bool is_signed = false;
    bool pointer = false;
    // A pointer that its type, as written, names as a class's iterator: a
    // member type that the class's `begin()` returns, as
    // `std::array<int, 3>::iterator`, which a library may make an `int*`.
    bool iterator = false;
    bool reference = false;
    bool is_const = false;
    // An array, which decays to a pointer, as a string literal's `const char[4]`.
    bool array = false;
    bool floating = false;
    // `bool`, and plain `char`, whose signedness is the platform's.
    bool boolean = false;
    bool plain_char = false;
    // The width in bits of a fundamental arithmetic type, `bool`'s 1; else 0.
    std::uint32_t bits = 0;
    // An enumeration's values ([dcl.enum]) are those of an integer of
    // `enumeration_bits` bits, signed or not: its fixed underlying type, or
    // else the smallest bit-field that holds its enumerators. 0 for another type.
    std::uint32_t enumeration_bits = 0;
    bool enumeration_signed = false;
    // The class or enumeration the type names, below references and cv-qualifiers.
    std::optional<decl_ref> declaration;
    // May refer to an object it does not own: a reference, a pointer to an
    // object, a class marked `gsl::Pointer`; an owner (`gsl::Owner` or
    // `inferred`) through its type arguments or what it is a handle to, and
    // an inferred one also through its members and bases other than the
    // pointers a user-provided destructor manages; a standard class other than an iterator or a
    // range through its type arguments; another class through its members
    // and bases. A class marked `cpp2::erases` does not.
    bool refers = false;
    // Refers, or holds a copy of a value whose type it does not name, which
    // may refer: a class marked `cpp2::erases`, as `std::function` and
    // `std::any` are by the default rules, also as a part.
    bool may_refer = false;
    // A class marked `cpp2::erases` itself, which holds a copy of the value
    // it is made from.
    bool erases = false;
    // A class marked `cpp2::runs` itself, which uses what it holds until it ends.
    bool runs = false;
    // A class with data of its own that a view of it refers into: an owner,
    // marked `gsl::Owner` (a standard string or container) or `inferred`, a
    // standard class other than an iterator or a range, or another class
    // with such a member or base.
    bool holds = false;
    // A `gsl::Owner` class, as a standard string or container, which holds
    // its data itself rather than in its template arguments' types; a class
    // its borrow rule marks so is one.
    bool owner = false;
    // The class's `gsl::Owner`, `gsl::Pointer` or `cpp2::value` marking,
    // by its borrow rule or else its attribute, Clang's own on standard
    // types included.
    gsl_category attribute = gsl_category::none;
    // For a class without an attribute, the category P1179 infers from its
    // shape: an owner is a container or has a unary `*`, is not an iterator
    // and has a non-trivial destructor, or has an owner member or public
    // base; a pointer is an iterator, a range without a user-provided
    // destructor, a trivially copyable class with a unary `*` or `->`, or a
    // closure or a class with a trivial destructor that has a pointer or
    // reference member or a pointer base, as a closure capturing by reference.
    gsl_category inferred = gsl_category::none;
    // An owner of one object through a unary `*`, or of an array through a
    // `[]`, with no `begin`, that holds it elsewhere than in itself, as a
    // smart pointer does and `std::optional` does not: moving it transfers
    // that object rather than moving it.
    bool handle = false;
    // A function expression's closure that holds a pointer to the object of
    // the member function it is in, which its body names as `this`.
    bool captures_this = false;
    // The type a reference refers to, or a pointer to an object points to.
    std::optional<type_ref> pointee;
    // A class template specialization's type arguments, a pack's expanded.
    std::vector<type_ref> arguments;
    // The classes a class derives from, directly or not.
    std::vector<decl_ref> bases;
    // What a list `(a, b)` initializes in order: an aggregate's bases and
    // members, a `std::pair`'s or `std::tuple`'s elements.
    std::vector<type_ref> elements;
};

// What passing an lvalue does that moving it would not.
enum class unmoved_argument : std::uint8_t {
    none,
    copied,      // copies it, where its class has a move
    overloaded,  // calls another overload than the one that takes it moved
};

// An implicit conversion of a value from one arithmetic type to another.
struct narrowing_conversion final {
    type_ref from = 0;
    type_ref to = 0;
};

// A function body that a call may run: the function's declaration when it is
// declared in the translated file, and the context its body is bound in.
struct callee_body final {
    std::optional<cpp2_ref> cpp2_declaration;
    context_id context = pattern_context;
};

// How a function that a call resolves to takes one argument.
struct parameter_info final {
    passing how = passing::in;
    type_ref type{};
    // `[[clang::lifetimebound]]`.
    bool lifetimebound = false;
    // `[[cpp2::takes_ownership]]`: the callee ends the lifetime of what its
    // pointer argument points to, now or through the owner it makes.
    bool takes_ownership = false;
    // `[[cpp2::reinitializes]]`: the callee gives the argument a new value
    // whatever the old one was.
    bool reinitializes = false;
    // For a constructor's, whether the object it makes may keep a borrow of
    // its argument when its body does not say.
    bool may_keep = false;
    // The operands that keep a borrow of its argument
    // (`[[clang::lifetime_capture_by]]`, which the default borrow rules write
    // for a standard container's insertion of a borrow): `captured_by_object` for the
    // object, else a parameter's index.
    std::vector<std::int32_t> captured_by;
    static constexpr std::int32_t captured_by_object = -1;
    // For a forwarding parameter of a member that a rule marks
    // `clang::lifetime_capture_by(this)` as a whole, the `value_type` of the
    // object's class: the object keeps an element made from the argument,
    // as `insert(K&&)` of a `std::flat_set<std::string_view>` given a
    // `std::string` does. Also for an iterator that a member template takes.
    std::optional<type_ref> captured_as;
    // The argument is an iterator or a range of elements that may refer,
    // copies of which the object keeps, as `insert(first, last)` does.
    bool captured_elements = false;
};

// The function a call resolves to.
struct callee_info final {
    decl_ref function{};
    std::vector<parameter_info> parameters;
    // How a non-static member function other than a constructor takes its
    // object, `this`: `in` when it is const, `move` when it is `&&`-qualified,
    // else `inout`. `parameters` does not hold it.
    std::optional<passing> object;
    // A UFCS call that resolves to a member function.
    bool member = false;
    // `[[clang::lifetimebound]]` on the object.
    bool object_lifetimebound = false;
    // `[[clang::reinitializes]]` on the member function: the callee gives the
    // object a new value whatever the old one was.
    bool reinitializes_object = false;
    // `[[cpp2::finishes]]` on the member function: its object, of a class
    // that `runs`, no longer uses what it held.
    bool finishes_object = false;
    bool constructor = false;
    // A function whose body Clang has is a coroutine: its result keeps the
    // objects its reference parameters bind, and what its pointer and borrow
    // parameters refer into, in its frame.
    bool coroutine = false;
    // A pure virtual function, `= 0`.
    bool pure = false;
    // A call of a virtual member function that may run an override: not a
    // `final` one, nor one on an object whose dynamic type is known.
    bool dispatched = false;
    // A virtual function's overriders that the translation defines, and
    // whether they are all that can exist: the function or its class is
    // final, or its class is declared in the translated file.
    std::vector<callee_body> overriders;
    bool overriders_known = false;
    // The function's markings, by its borrow rule or its attributes.
    invalidation invalidates = invalidation::derived;
    result_borrow result = result_borrow::derived;
    // A subscript operator marked `cpp2::aliasing_index`: different indexes
    // may name one element.
    bool aliasing_index = false;
    // The callee's declaration, when it is declared in the translated file,
    // in Cpp2 or on a Cpp1 line; the generated node of one a metafunction
    // generates.
    std::optional<cpp2_ref> cpp2_declaration;
    // The context the callee's body is bound in: its instantiation's, or
    // else the pattern's.
    context_id context = pattern_context;

    // The parameter `index`, or null when there is none.
    [[nodiscard]] auto parameter(std::size_t index) const -> const parameter_info* {
        return index < parameters.size() ? &parameters[index] : nullptr;
    }
};

// The element `[1]` that a subscript `x[1]` through `callee` (none for a
// built-in subscript) names: its index when that is a decimal integer
// literal, so that equal text is an equal index, and `callee` is not marked
// `cpp2::aliasing_index`; else empty, any element. Different elements are
// apart.
inline auto element_index(const expression_text& text, const expression& node, const callee_info* callee)
    -> std::string {
    if (node.kind != expression_kind::subscript || node.children.size() != 2) return {};
    if (callee != nullptr && callee->aliasing_index) return {};
    const auto& index = node.children[1];
    if (index.kind != expression_kind::literal || index.last != index.first + 1) return {};
    const auto& digits = text.tokens[index.first].text;
    const auto decimal = text.tokens[index.first].kind == expression_token_kind::number && !digits.empty() &&
        std::ranges::all_of(digits, [](char value) { return value >= '0' && value <= '9'; }) &&
        (digits.size() == 1 || digits.front() != '0');
    return decimal ? "[" + digits + "]" : std::string{};
}

// What a Cpp1 function's body does to its operands: its object and its
// reference and pointer parameters. An operand's objects are at a depth,
// the pointers followed from it: 0 is the object a reference binds, 1 what
// a pointer it holds, or a pointer parameter, points to. A place is also in
// a member of the operand: the member path reached at depth 0, `""` for all
// of it, which a deeper place keeps while each pointer followed is one an
// owner holds into what it owns. A pointer that may point anywhere, as a
// public one, makes the place `known` false: all of the operand at that
// depth and all it holds. `owns`: whether what changes there may own
// anything, as an owner or a class with one does and an `int` does not. The places whose structure the body may change,
// which invalidates the borrows of what they own (ending an object's
// lifetime changes what holds it, one shallower). The borrows it stores:
// into an operand's place, of an operand's place, and whether those are all
// it stores into its object's pointer and reference members. And the place
// its reference result binds or its pointer result points to. Unknown
// without a body Clang has.
struct body_effect final {
    static constexpr std::int32_t object_operand = -1;
    // A namespace-scope or static object, whose name begins the place's path:
    // only the `into` of a store.
    static constexpr std::int32_t global_operand = -2;
    struct place final {
        std::int32_t operand = object_operand;
        std::uint8_t depth = 0;
        std::string path;
        bool known = true;
        bool owns = true;
        // A change assumed of a call that runs no body known here, rather than one a body makes.
        bool assumed = false;
        // A change that may end the lifetime of what the place owns, by a
        // destructor call, `delete` or a call that runs no body known here,
        // rather than only move it, as relocating does, or point elsewhere,
        // as an assignment does.
        bool ends = true;
        // A change that keeps the addresses of what the place owns
        // (`cpp2::lifetime_const("addresses")`), and invalidates only iterators.
        bool positions = false;
        // Of a store's `from` or a result: past a borrow that the operand
        // holds, as a member that is a pointer or a view, rather than only in
        // what it owns.
        bool borrows = false;
        // The index of the capture through which the operand, a Cpp1 lambda, reaches it, or -1.
        int capture = -1;

        auto operator==(const place&) const -> bool = default;
    };
    struct store final {
        place into;
        place from;
    };
    bool known = false;
    // A const member function with no body: its changes are taken from `const`, its result from nothing.
    bool bodiless = false;
    std::vector<place> changes;
    std::vector<store> stores;
    bool stores_known = true;
    // The namespace-scope and static objects, by name, from which it may take away what is stored there.
    std::vector<std::string> clears;
    // It calls a function with no body known here, which may take away what is stored in any of them.
    bool may_clear_any = false;
    std::optional<place> returns_object;
    std::vector<std::optional<place>> returns_parameters;
    // Where the body reads past a borrow that an operand, a class or a
    // reference to one, holds: the operand and the depth.
    std::vector<std::pair<std::int32_t, std::uint8_t>> reads;

    [[nodiscard]] auto reads_past(std::int32_t operand) const -> bool {
        return std::ranges::any_of(reads, [&](const auto& each) { return each.first == operand; });
    }
};

// What a call's result refers into (`origin_of`): its object and the
// argument of each parameter, each at the place in it that the result's
// reference binds, its pointer points to or its borrows refer to, as a body
// returns one (`body_effect::returns_object`). A place `assumed` is P1179's
// default for a call that runs no body known here.
struct result_origin final {
    std::optional<body_effect::place> object;
    std::vector<std::optional<body_effect::place>> parameters;
};

// The origin of the result of a call of `callee`: none with
// `cpp2::result("none")`; the operands its markings, by attribute or borrow
// rule, name (`clang::lifetimebound`, or the object of a member marked
// `cpp2::result`); else what the body Clang has returns; else, with no body
// known here, the object and each parameter that is a reference, a pointer or
// a borrow whose type can hold what the result refers to, assumed.
auto origin_of(const facts& known, const callee_info& callee) -> result_origin;
// Why a report that rests on an assumed origin is a warning, and how to make it shown.
constexpr auto assumed_origin = std::string_view{
    "no body of the function that returned it is known here - define the function where it is seen, or mark it "
    "'cpp2::result(\"none\")' or what it returns into 'clang::lifetimebound', or give it a borrow rule"};

// What an object a constructor whose body has `effect` constructs holds:
// its stores into the object, or into what its members own or point to, from
// its arguments. Unknown when the body may store what its stores do not say.
auto held_arguments(const body_effect& effect) -> std::optional<std::vector<body_effect::store>>;

struct decl_info final {
    std::string qualified_name;
    std::string file;
    std::uint32_t line = 0;
    // The declaration, when it is declared in the translated file, in Cpp2
    // or on a Cpp1 line; the generated node of one a metafunction generates.
    std::optional<cpp2_ref> cpp2;
    // The class or enumeration that declares it, for a member.
    std::optional<decl_ref> parent;
    // A non-static data member.
    bool field = false;
    // A namespace-scope or static object.
    bool global = false;
    // The member that a structured binding names, as `first`, or `get<1>`.
    std::string element;
};

// Each query answers `std::nullopt` (or an empty list) for what is unknown or
// dependent in that context; checks skip such nodes.
class facts {
public:
    virtual ~facts() = default;
    // The contexts of a function or class: the pattern first, then each instantiation.
    [[nodiscard]] virtual auto contexts(const cpp2_ref& entity) const -> std::vector<context_id> = 0;
    // An instantiation's name, such as "show<int>".
    [[nodiscard]] virtual auto context_name(context_id context) const -> std::string = 0;
    [[nodiscard]] virtual auto type_of(const cpp2_ref& node, context_id context) const
        -> std::optional<type_ref> = 0;
    [[nodiscard]] virtual auto category(const cpp2_ref& node, context_id context) const
        -> std::optional<value_category> = 0;
    [[nodiscard]] virtual auto callee(const cpp2_ref& call, context_id context) const
        -> std::optional<callee_info> = 0;
    // The declaration a name refers to.
    [[nodiscard]] virtual auto declaration(const cpp2_ref& name, context_id context) const
        -> std::optional<decl_ref> = 0;
    // The types a pack expands to.
    [[nodiscard]] virtual auto pack(const cpp2_ref& node, context_id context) const
        -> std::vector<type_ref> = 0;
    // The implicit conversion of the value of `node` that can lose it, as by
    // `i = d`, `f(n)`, `return n;` or `i += d` for an integer `i` or
    // parameter: a floating-point value to an integer, or an integer to a type
    // that cannot hold all of its type's values, not a constant that the type
    // holds; not in a braced initialization, which rejects it.
    [[nodiscard]] virtual auto narrowing(const cpp2_ref& node, context_id context) const
        -> std::optional<narrowing_conversion> {
        (void)node;
        (void)context;
        return std::nullopt;
    }
    // What not moving `name` costs, a local or parameter or the last name of a
    // path of its members, as an argument or the value of an initialization or assignment.
    [[nodiscard]] virtual auto unmoved(const cpp2_ref& name, context_id context) const -> unmoved_argument {
        (void)name;
        (void)context;
        return unmoved_argument::none;
    }
    [[nodiscard]] virtual auto type(type_ref value) const -> const type_info& = 0;
    [[nodiscard]] virtual auto decl(decl_ref value) const -> const decl_info& = 0;
    [[nodiscard]] virtual auto owns(type_ref value) const -> ownership = 0;
    // Whether two types are the same, ignoring top-level cv-qualifiers.
    [[nodiscard]] virtual auto same(type_ref left, type_ref right) const -> bool = 0;
    [[nodiscard]] virtual auto satisfies(type_ref value, std::string_view concept_name) const
        -> std::optional<bool> = 0;
    // The effect of the body of `function`, a Cpp1 function a call resolves to.
    // A call that dispatches runs no body known here.
    [[nodiscard]] virtual auto effect(decl_ref function, bool dispatched) const -> body_effect {
        (void)function;
        (void)dispatched;
        return {};
    }
    // The namespace-scope and static objects, by name, from which the end of
    // an object of type `value` may take away what is stored there.
    [[nodiscard]] virtual auto cleared_by_end(type_ref value) const -> std::vector<std::string> {
        (void)value;
        return {};
    }
};

// The facts of one file of a translation, its main file (0) or a header
// (n), as checks of that file's program read them: its nodes are in file 0,
// and a declaration in another file is none of its own.
class file_facts final : public facts {
public:
    file_facts(const facts& all, std::uint32_t file) : all_{all}, file_{file} {}

    [[nodiscard]] auto contexts(const cpp2_ref& entity) const -> std::vector<context_id> override;
    [[nodiscard]] auto context_name(context_id context) const -> std::string override;
    [[nodiscard]] auto type_of(const cpp2_ref& node, context_id context) const
        -> std::optional<type_ref> override;
    [[nodiscard]] auto category(const cpp2_ref& node, context_id context) const
        -> std::optional<value_category> override;
    [[nodiscard]] auto callee(const cpp2_ref& call, context_id context) const
        -> std::optional<callee_info> override;
    [[nodiscard]] auto declaration(const cpp2_ref& name, context_id context) const
        -> std::optional<decl_ref> override;
    [[nodiscard]] auto pack(const cpp2_ref& node, context_id context) const -> std::vector<type_ref> override;
    [[nodiscard]] auto narrowing(const cpp2_ref& node, context_id context) const
        -> std::optional<narrowing_conversion> override;
    [[nodiscard]] auto unmoved(const cpp2_ref& name, context_id context) const -> unmoved_argument override;
    [[nodiscard]] auto type(type_ref value) const -> const type_info& override;
    [[nodiscard]] auto decl(decl_ref value) const -> const decl_info& override;
    [[nodiscard]] auto owns(type_ref value) const -> ownership override;
    [[nodiscard]] auto same(type_ref left, type_ref right) const -> bool override;
    [[nodiscard]] auto satisfies(type_ref value, std::string_view concept_name) const
        -> std::optional<bool> override;
    [[nodiscard]] auto effect(decl_ref function, bool dispatched) const -> body_effect override {
        return all_.effect(function, dispatched);
    }
    [[nodiscard]] auto cleared_by_end(type_ref value) const -> std::vector<std::string> override {
        return all_.cleared_by_end(value);
    }

private:
    [[nodiscard]] auto in(cpp2_ref node) const -> cpp2_ref;
    [[nodiscard]] auto out(const std::optional<cpp2_ref>& node) const -> std::optional<cpp2_ref>;

    const facts& all_;
    std::uint32_t file_;
    // The declarations read, with their nodes as this file's.
    mutable std::map<decl_ref, decl_info> decls_;
};

}
