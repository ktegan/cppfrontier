#pragma once

#include "../facts.hpp"
#include "type_shape.hpp"

#include <memory>
#include <set>
#include <unordered_map>

namespace clang {
class CXXConstructorDecl;
class CXXMethodDecl;
class Expr;
class FunctionDecl;
}

namespace cppfrontier {

// Whether a call of `method` on `object` (null when not known) may run an
// override, as Clang's devirtualization decides: `method` is virtual, and
// neither it nor the class of `object` is `final`, nor is `object`, seen
// through a last use or `std::move`, a local, parameter or member of class
// type, not a reference or pointer, whose dynamic type is its declared type.
[[nodiscard]] auto dispatches(const clang::CXXMethodDecl& method, const clang::Expr* object) -> bool;

// Whether the object that `constructor`, whose body does not say, makes may
// keep a borrow of its argument `index`: one it takes by non-const reference
// or pointer, or by reference to a type that can reach an object of a type
// the class refers to, as a call's result may refer into it.
[[nodiscard]] auto may_keep(type_shape& shapes, const clang::CXXConstructorDecl& constructor, unsigned index) -> bool;

// What the body of a Cpp1 function does to its operands, its object and its
// reference and pointer parameters, read from Clang's AST and kept per
// function. A body reaches an operand's objects at a depth, the pointers
// followed from it: through `.` members, a local reference or pointer to
// one and a reference or pointer a callee returns to one, at the same
// depth; through `*`, `->` or `[]` on a pointer it holds, `[]` on an array
// and a reference member, a pointer that is never null, one deeper, as an
// owner's elements are. A pointer parameter's object is at depth 1. At depth
// 0 a place is in a member, by its `.` path; a class marked `gsl::Owner`
// is one place, and the pointers it holds point into what it owns, so a
// place past one stays in the member that holds it. Any other pointer may
// point anywhere: a place past it is all of the operand at its depth and all
// the operand holds. A change records whether what changes may own anything
// (an owner, a class with one, any place in an owner). A local constructed
// with operands holds what its constructor's summary stores from them into
// it (`held_arguments`), as the caller's object does; when that is unknown,
// the first it takes by non-const reference or pointer, which it may keep,
// and a change through it is `assumed`. Past a pointer it holds are those
// operands' places. One rule, applied
// recursively: assigning an object or a part of
// it, `++` or `--`, a member call whose body changes its object, and passing
// it to a reference or pointer parameter whose body changes it, change its
// structure, which invalidates the borrows of what it owns; `delete` and an
// explicit destructor call end its lifetime, which changes the structure of
// what holds it, one shallower (at depth 0, the operand's). So writing an
// element, `*(_M_start + n) = x`, changes the element, which invalidates
// only the borrows of what the element owns. A function without a body, a
// recursive call, a virtual call that may run an override and a call deeper
// than `depth_limit` change all they are given by non-const reference or
// pointer, as a call through a pointer does by its prototype, and a const member function among them changes its object's
// mutable members that hold an owner; such a change is `assumed`, and a
// summary made with such a call is kept as it is. A builtin has no body: one that takes a reference, as
// `std::move`, `std::forward` and `std::addressof`, returns its first
// argument and changes nothing it is given by reference. A lambda's body is
// read as part of the body that writes it, a generic lambda's as its call
// operator's specializations. Assigning a pointer
// to an operand's object to a part of an operand, or initializing a member,
// or by placement new an object, with one, stores a borrow. What a
// function's borrow markings say, by a rule or attribute, is taken in place of
// what its body does.
class body_summaries final {
public:
    static constexpr std::size_t depth_limit = 24;

    // `rules`: the borrow rules, which mark the owners.
    body_summaries(clang::ASTContext& context, std::shared_ptr<const borrow_rules> rules)
        : rules_{std::move(rules)}, shapes_{context, rules_.get()} {}

    [[nodiscard]] auto of(const clang::FunctionDecl* function) -> const body_effect&;
    // The effect of a call of `function` that runs no body known here.
    [[nodiscard]] auto without_body(const clang::FunctionDecl* function) -> const body_effect&;
    // The namespace-scope and static objects that the destructors of a `record` object, its bases' and its
    // members' clear (`body_effect::clears`); in `any`, whether one outside `std` may clear any of them.
    [[nodiscard]] auto cleared_by_end(const clang::CXXRecordDecl& record, bool* any = nullptr) -> std::vector<std::string>;

    [[nodiscard]] auto shapes() -> type_shape& { return shapes_; }

private:
    std::shared_ptr<const borrow_rules> rules_;
    type_shape shapes_;
    std::unordered_map<const clang::FunctionDecl*, body_effect> made_;
    std::unordered_map<const clang::FunctionDecl*, body_effect> fallbacks_;
    std::set<const clang::FunctionDecl*> active_;
    const body_effect unknown_{};
};

}
