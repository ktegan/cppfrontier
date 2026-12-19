#pragma once

#include "../facts.hpp"

#include <set>
#include <unordered_map>

namespace clang {
class FunctionDecl;
}

namespace cppfrontier {

// What the body of a Cpp1 function does to the structure of its object and
// of what each reference parameter binds, read from Clang's AST and kept
// per function. One rule, applied recursively: a body changes an operand
// when it assigns to it or to a member of it (through `.`, as
// `_M_impl._M_finish`, a local reference or pointer to it, a local
// constructed with it by non-const reference, which may keep it, or a
// reference a callee returns to it), calls a non-const member function on
// it whose body changes its object, or passes it to a non-const reference
// parameter whose body changes it, or to a non-const pointer parameter. Writing
// through a pointer the object holds, as `*(_M_start + n) = x`, changes no
// operand. A function without a body, a recursive call, a virtual call that
// may run an override and a call deeper than `depth_limit` change all they
// are given; a summary made with such a call is kept as it is. A builtin has no body: one that takes a reference, as
// `std::move`, `std::forward` and `std::addressof`, returns its first
// argument and changes nothing it is given by reference.
class body_summaries final {
public:
    static constexpr std::size_t depth_limit = 24;

    struct summary final {
        body_effect effect;
        // Which operands its reference result is, or is a member of.
        bool returns_object = false;
        std::vector<bool> returns_parameters;
    };

    [[nodiscard]] auto of(const clang::FunctionDecl* function) -> const summary&;

private:
    std::unordered_map<const clang::FunctionDecl*, summary> made_;
    std::set<const clang::FunctionDecl*> active_;
    const summary unknown_{};
};

}
