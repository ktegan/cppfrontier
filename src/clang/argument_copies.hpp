#pragma once

#include "../chain.hpp"
#include "../facts.hpp"

#include <clang/AST/DeclCXX.h>
#include <clang/AST/Expr.h>

#include <map>
#include <utility>

// What passing a value to a parameter does that moving it would not: a copy,
// read through the bodies of the forwarding functions it is passed on by, or
// the call of another overload.

namespace cppfrontier {

// What a function does with the argument for one of its parameters.
struct argument_fate final {
    // The class whose copy constructor or copy assignment takes the argument,
    // which is not trivially copyable, or null.
    const clang::CXXRecordDecl* copied = nullptr;
    // The function has an overload that takes a moved argument there, and is
    // otherwise the same.
    bool overloaded = false;
};

class argument_copies final {
public:
    // What `function` does with argument `index`: a forwarding parameter's is
    // that of the first call or construction in the body, or in a constructor's
    // initializers, that its `std::forward` is an argument of.
    [[nodiscard]] auto fate(const clang::FunctionDecl* function, unsigned index) -> argument_fate;

    // What not moving `argument`, whose fate is `value`, costs: nothing for
    // one that is not a modifiable lvalue or is trivially copyable.
    [[nodiscard]] static auto unmoved(const clang::Expr* argument, const argument_fate& value) -> unmoved_argument;

private:
    using parameter = std::pair<const clang::FunctionDecl*, unsigned>;

    [[nodiscard]] auto forwarded(const clang::FunctionDecl* function, unsigned index) -> argument_fate;

    std::map<parameter, argument_fate> known_;
    // The parameters whose bodies are being read.
    chain<parameter> reading_;
};

// The expression that `value` names or computes, without parentheses and the
// implicit conversions of a reference to it.
[[nodiscard]] auto referred(const clang::Expr* value) -> const clang::Expr*;

}
