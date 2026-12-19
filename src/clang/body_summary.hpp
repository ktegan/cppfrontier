#pragma once

#include "../facts.hpp"

#include <set>
#include <unordered_map>

namespace clang {
class FunctionDecl;
}

namespace cppfrontier {

// What the body of a Cpp1 function does to its operands, its object and
// its reference and pointer parameters, read from Clang's AST and kept per
// function. A body reaches an operand's objects at a depth, the pointers
// followed from it: through `.` members, a local reference or pointer to
// one and a reference or pointer a callee returns to one, at the same
// depth; through `*`, `->` or `[]` on a pointer it holds, `[]` on an array
// and a reference member, a pointer that is never null, one deeper, as an
// owner's elements are. A pointer parameter's object is at depth 1. A local
// constructed with one by non-const reference or pointer may keep it, so
// it holds it: the local's objects one deeper are the operand's. Each depth
// changed is recorded, so a change to a holder's own member keeps one
// through its pointers. One rule, applied recursively:
// assigning an object or a part of it, `++` or `--`, a non-const member
// call whose body changes its object, and passing it to a non-const
// reference or pointer parameter whose body changes it, change its
// structure, which invalidates the borrows of what it owns; `delete` and an
// explicit destructor call end its lifetime, which changes the structure of
// what holds it, one shallower (at depth 0, the operand's). So writing an
// element, `*(_M_start + n) = x`, changes the element, which invalidates
// only the borrows of what the element owns. A function without a body, a
// recursive call, a virtual call that may run an override and a call deeper than
// `depth_limit` change all they are given by non-const reference or
// pointer; a summary made with such a call is kept as it is. A builtin has
// no body: one that takes a reference, as `std::move`, `std::forward` and
// `std::addressof`, returns its first argument and changes nothing it is
// given by reference. Assigning a pointer to an operand's object to a part
// of an operand stores a borrow.
class body_summaries final {
public:
    static constexpr std::size_t depth_limit = 24;

    [[nodiscard]] auto of(const clang::FunctionDecl* function) -> const body_effect&;

private:
    std::unordered_map<const clang::FunctionDecl*, body_effect> made_;
    std::set<const clang::FunctionDecl*> active_;
    const body_effect unknown_{};
};

}
