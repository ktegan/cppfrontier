#pragma once

#include "../scope_model.hpp"

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

// What a borrow, a value that refers into another object's storage, depends
// on, for the `invalidated-view` check.

namespace cppfrontier::safety_detail {

// What a borrow depends on: the object `root` names, itself at `level` 0,
// or what it owns `level` owners deep, as an element of a container. `path`
// is the member path at each level, a `/` for each owner: `a.b/c` is the
// member `c` of what the member `a.b` owns, `a.b/[1]c` that of its element
// `[1]`, which a level without an index may be. At the deepest level, the loan
// is of all that its path owns. `position`: a position in what it owns, as an
// iterator, rather than an element's address. In a summarized function, a
// loan of a parameter's `referent` is of what the argument's value refers
// into rather than of the argument, and at `referent` 2 of what the values
// there refer into, and so on. `placed`: of an object placed in that
// storage, which a pointer converted from a pointer to another type points
// to, and which the storage's scope or owner does not end. `handled`: bit
// k - 1 for a level k that is what a handle at level k - 1 owns, as a smart
// pointer's object, which moving the handle or pointing it elsewhere does
// not move.
struct loan final {
    const scope_model::entry* root = nullptr;
    std::string path;
    std::uint8_t level = 0;
    bool position = false;
    std::uint8_t referent = 0;
    bool placed = false;
    std::uint8_t handled = 0;
    // How a function expression captured a borrow it holds: an address, `x&$`,
    // a view by value, `v$`, or the object of the member function it is in, `this`.
    enum class capture : std::uint8_t { none, address, view, object };
    capture captured = capture::none;
    // The by-value capture, `x$`, of a parameter's view that holds it, with
    // `-view-capture-warnings`.
    const expression_text* view = nullptr;
    // A borrow only assumed kept, by a constructor whose body says nothing of
    // what it stores (`kept`), or, `returned`, by a call's result, or,
    // `stored`, by what a call may store into, of a call that runs no body
    // known here; not part of what the loan is.
    bool kept = false;
    bool returned = false;
    bool stored = false;
    // Held by a class marked `cpp2::runs`, as a `std::jthread`, which uses it
    // until a member marked `cpp2::finishes`, or until it ends.
    bool running = false;
    // The object a coroutine's frame keeps by reference and reads when it
    // runs: any change to it or within it ends the loan.
    bool frame = false;

    bool operator==(const loan& other) const {
        return root == other.root && path == other.path && level == other.level && position == other.position &&
            referent == other.referent && placed == other.placed && handled == other.handled &&
            captured == other.captured && view == other.view && running == other.running && frame == other.frame;
    }
};
using loans = std::vector<loan>;

inline constexpr auto deepest = std::uint8_t{3};

// Adds each of `from` to `to` once: one that is assumed kept in one of them
// and shown in the other is shown.
auto add(loans& to, const loans& from) -> void;

// What a value refers into: `in`, the objects that a glvalue is or is in,
// and `to`, those that its value, a borrow, refers into.
struct referents final {
    loans in;
    loans to;
};

// `values` one owner deeper: what the objects they are own, or their
// element `index`; with `handle`, what handles own.
[[nodiscard]] auto owned(const loans& values, bool position, std::string_view index = {}, bool handle = false)
    -> loans;

// `values` at their member `member`.
[[nodiscard]] auto member_of(const loans& values, const std::string& member) -> loans;

// `value` within `base`: its levels below `base`'s, its member path at
// level 0 continuing `base`'s.
[[nodiscard]] auto within_loan(loan base, const loan& value) -> loan;

// Whether one path is the other's or within it, level by level, to the end
// of the shorter. At a level, elements of different indexes are apart and a
// level without an index may be any element; a member is within a member
// whose path it continues, and an empty member path is all of the level.
[[nodiscard]] auto overlaps(std::string_view left, std::string_view right) -> bool;

}
