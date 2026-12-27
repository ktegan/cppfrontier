#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

// The markings that the typed checks read: attributes that say what a class
// is, what a function does to the borrows of what its object owns, what its
// result borrows from, and which objects it gives a new value. Written in Cpp1 source, or
// attached to declarations by borrow rules files: the defaults that ship
// with the compiler, unless `-no-default-borrow-rules`, and the files of
// `-borrow-rules=path`.

namespace cppfrontier {

// The attributes, by the name written in `[[ ]]`.
namespace borrow_attributes {
inline constexpr auto owner = "gsl::Owner";
inline constexpr auto pointer = "gsl::Pointer";
inline constexpr auto lifetime_const = "gsl::lifetime_const";
inline constexpr auto lifetime_bound = "clang::lifetimebound";
inline constexpr auto captured_by = "clang::lifetime_capture_by";
inline constexpr auto reinitializes_object = "clang::reinitializes";
inline constexpr auto value = "cpp2::value";
inline constexpr auto lifetime_const_for = "cpp2::lifetime_const";
inline constexpr auto invalidates = "cpp2::invalidates";
inline constexpr auto result = "cpp2::result";
inline constexpr auto aliasing_index = "cpp2::aliasing_index";
inline constexpr auto takes_ownership = "cpp2::takes_ownership";
inline constexpr auto stores = "cpp2::stores";
inline constexpr auto erases = "cpp2::erases";
inline constexpr auto runs = "cpp2::runs";
inline constexpr auto finishes = "cpp2::finishes";
inline constexpr auto reinitializes = "cpp2::reinitializes";
}

// A class's `gsl::Owner`, `gsl::Pointer` or `cpp2::value`.
enum class borrow_kind : std::uint8_t { unset, owner, pointer, value };

// A function's `gsl::lifetime_const`, `cpp2::lifetime_const("addresses")`,
// `cpp2::lifetime_const("handles")` or `cpp2::invalidates`.
enum class borrow_effect : std::uint8_t { unset, lifetime_const, keeps_addresses, keeps_handles, invalidates };

// A function's `cpp2::result("positions")`, `cpp2::result("addresses")` or
// `cpp2::result("none")`.
enum class borrow_result : std::uint8_t { unset, positions, addresses, nothing };

// The markings of one declaration.
struct borrow_marks final {
    borrow_kind kind = borrow_kind::unset;
    borrow_effect effect = borrow_effect::unset;
    borrow_result result = borrow_result::unset;
    // `cpp2::aliasing_index` on a subscript operator.
    bool aliasing_index = false;
    // `cpp2::stores("none")`: the function stores no borrow of an argument.
    bool stores_nothing = false;
    // `cpp2::stores("global")`: it stores what its object refers to where that
    // outlives the caller, as `std::thread::detach` does.
    bool stores_global = false;
    // `cpp2::erases` on a class: it holds a copy of a value of a type it does
    // not name, as `std::function` does.
    bool erases = false;
    // `cpp2::runs` on a class, which `erases` too: it uses what that value
    // refers to until a member marked `cpp2::finishes`, or until it ends, as
    // `std::jthread` does.
    bool runs = false;
    bool finishes = false;
    // `clang::lifetimebound` on the function, for its object.
    bool this_bound = false;
    // The parameters, counted from 0, marked `clang::lifetimebound`.
    std::vector<std::size_t> bound;
    // The parameters, counted from 0, marked `clang::lifetime_capture_by(this)`:
    // the object keeps a borrow of the argument.
    std::vector<std::size_t> captured;
    // `clang::lifetime_capture_by(this)` on the function, which only a rule
    // writes: each reference parameter to a type that may refer into another
    // object is so marked, unless the source marks a parameter.
    bool captures = false;
    // `cpp2::takes_ownership` on a parameter: the function ends the lifetime
    // of what its pointer argument points to, now or through the owner it
    // makes. `owning`: the parameters, counted from 0, so marked.
    bool takes_ownership = false;
    std::vector<std::size_t> owning;
    // `clang::reinitializes` on a member function: it gives its object a new
    // value whatever the old one was, as `clear()` does.
    bool reinitializes_this = false;
    // `cpp2::reinitializes` on a parameter: the function so gives its
    // argument one. `reinitialized`: the parameters, counted from 0, so marked.
    bool reinitializes = false;
    std::vector<std::size_t> reinitialized;
};

// Adds the attribute `attribute`, as `cpp2::result("none")`, to `marks`,
// or returns what is wrong with it. An argument may be written without its
// quotes.
[[nodiscard]] auto add_borrow_marking(std::string_view attribute, borrow_marks& marks)
    -> std::optional<std::string>;

// A borrow rule: attributes attached to a declaration.
struct borrow_rule final {
    // The declaration, qualified, without template arguments.
    std::string name;
    // The parameter types as written, where a `_` that is not part of a
    // name stands for any text; none matches any list.
    std::optional<std::vector<std::string>> parameters;
    borrow_marks marks;
};

class borrow_rules final {
public:
    // Adds `rule`, replacing a rule of the same declaration.
    auto add(borrow_rule rule) -> void;

    // The rule of the class or function `name` (as `borrow_rule::name`)
    // whose parameter types are spelled `parameters`: one whose parameter
    // list matches before one without.
    [[nodiscard]] auto find(std::string_view name, const std::vector<std::string>& parameters = {}) const
        -> const borrow_rule*;

    [[nodiscard]] auto all() const -> const std::vector<borrow_rule>& { return rules_; }

private:
    std::vector<borrow_rule> rules_;
};

// Reads the rules of `text`, the file `file`, into `rules`; an error names
// the file and line.
[[nodiscard]] auto parse_borrow_rules(std::string_view text, std::string_view file, borrow_rules& rules)
    -> std::optional<std::string>;

// The rules of the defaults, with `defaults`, then of `files` in order, or
// the error of a file that does not read or parse. Each set is read once
// until a file changes.
struct loaded_borrow_rules final {
    std::shared_ptr<const borrow_rules> rules;
    std::string error;
};
[[nodiscard]] auto load_borrow_rules(bool defaults, const std::vector<std::string>& files)
    -> loaded_borrow_rules;

// A qualified name as a rule names it: without template arguments and the
// standard library's inline namespaces, `std::__cxx11::list<int>::insert`
// as `std::list::insert`.
[[nodiscard]] auto rule_name(std::string_view qualified) -> std::string;

// A type as a rule's parameter list spells it: without spaces.
[[nodiscard]] auto rule_type(std::string_view spelled) -> std::string;

}
