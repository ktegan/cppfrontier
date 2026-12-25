#pragma once

#include "../chain.hpp"

#include <clang/AST/ASTContext.h>
#include <clang/AST/Expr.h>
#include <clang/AST/ExprCXX.h>

#include <functional>
#include <optional>
#include <string>
#include <utility>

// What a call does with an argument, for the decision round: the parameter
// the callee binds it to, read from Clang's AST through the runtime's UFCS
// idiom and forwarding helpers, and, for a call that failed, asked of Sema
// again with the last uses among its arguments not moved.

namespace clang {
class Sema;
}

namespace cppfrontier {

// How a call takes an argument.
enum class argument_binding : std::uint8_t {
    // An lvalue reference that is not a forwarding reference, or a parameter
    // that the argument initializes only unmoved, as `std::span`'s.
    lvalue_reference,
    // A parameter of another kind, or the object of a member call.
    other,
    // Not known: the callee is deleted or invalid, or the parameter is a C
    // variadic one.
    unknown,
};

// What one use of a last use's name, in one context, tells: whether the call
// it is an argument of is ill-formed with it moved, and, if so, what the call
// with the last uses among its arguments not moved binds it to.
struct argument_fate final {
    bool ill_formed = false;
    // In a template's pattern, where the call is not resolved.
    bool dependent = false;
    // A copy constructor or copy assignment takes it, of a type that is not
    // trivially copyable.
    bool copies = false;
    // It is the object of a UFCS call.
    bool receiver = false;
    argument_binding binding = argument_binding::other;
    // Why, for reports.
    std::string reason;
};

class call_oracle final {
public:
    // `last_use` says whether an expression is the operand of a last use's
    // move, which a query passes as an lvalue.
    call_oracle(clang::ASTContext& context, clang::Sema& sema,
                std::function<bool(const clang::Expr*)> last_use);

    // How `function` takes argument `index`. A forwarding helper of the
    // runtime, `cpp2::impl::...(auto&& x)`, is read through to the call or
    // construction in its body that takes `x`, which may have failed.
    [[nodiscard]] auto parameter(const clang::FunctionDecl* function, unsigned index) -> argument_fate;

    // A CPP2_UFCS call `outer`, the call of `ufcs_receiver::operator()`: the
    // fate of its object (`index` -1) or of its argument `index`. The
    // receiver's failure overload is chosen when neither form takes the
    // call; when its object would work as an lvalue, its "implicit discard"
    // assertion (`cpp2:inout-last-use`) is the fact that the object binds a
    // non-const lvalue reference, not a user error.
    [[nodiscard]] auto ufcs(const clang::CallExpr* outer, int index, const clang::FunctionDecl* in)
        -> argument_fate;

    // A call that failed overload resolution, `parts[0](parts[1]...)` as its
    // RecoveryExpr holds it: rebuilt in `in` with every last use among the
    // arguments not moved, and the fate of argument `index` there, or, for a
    // UFCS call whose `parts[0]` is its `ufcs_function` call, -1 for its object.
    [[nodiscard]] auto requery(llvm::ArrayRef<const clang::Expr*> parts, int index, const clang::FunctionDecl* in)
        -> argument_fate;

    // A call `call` of a named function that is deleted, `std::ref(T&&)`, or
    // failed to instantiate, `cpp2::impl::braced<T>(x)`: the functions of its
    // name called in `in` with every last use among the arguments unmoved,
    // and the fate of argument `index` there; none when the callee is not a
    // function's name.
    [[nodiscard]] auto requery_call(const clang::CallExpr* call, unsigned index,
                                    const clang::FunctionDecl* in) -> std::optional<argument_fate>;

    // A construction of `type` from `arguments` that failed, `T(x)`: rebuilt
    // in `in` with every last use among them unmoved, and the fate of
    // argument `index` there; none when Sema cannot construct it so either.
    [[nodiscard]] auto construct(clang::QualType type, llvm::ArrayRef<const clang::Expr*> arguments, unsigned index,
                                 const clang::FunctionDecl* in) -> std::optional<argument_fate>;

private:
    [[nodiscard]] auto unmoved(const clang::Expr* value) const -> clang::Expr*;
    // The fate of argument `index` of a resolved UFCS call (`index` -1 for the object).
    [[nodiscard]] auto ufcs_target(const clang::CallExpr* outer, int index) -> argument_fate;
    // A UFCS call rebuilt from its `ufcs_function` call `inner` with `arguments`, all unmoved.
    [[nodiscard]] auto requery_ufcs(const clang::CallExpr* inner, llvm::ArrayRef<const clang::Expr*> arguments,
                                    int index, const clang::FunctionDecl* in) -> argument_fate;
    [[nodiscard]] auto see_through(const clang::FunctionDecl* function, unsigned index) -> argument_fate;

    clang::ASTContext& context_;
    clang::Sema& sema_;
    std::function<bool(const clang::Expr*)> last_use_;
    // The runtime helpers' parameters whose bodies `see_through` is reading.
    chain<std::pair<const clang::FunctionDecl*, unsigned>> seeing_;
};

// Whether `function` is a copy constructor or copy assignment of a type that
// is not trivially copyable, which a move does not do as well.
[[nodiscard]] auto copies_object(const clang::FunctionDecl* function) -> bool;

// Whether `function` is a member of the runtime's UFCS class `name`
// (`ufcs_function` or `ufcs_receiver`).
[[nodiscard]] auto is_ufcs_member(const clang::FunctionDecl* function, llvm::StringRef name) -> bool;

// Whether `function` is `cpp2::move`, `std::move`, `std::forward` or a
// `cpp2::impl::last_use` helper.
[[nodiscard]] auto is_move_helper(const clang::FunctionDecl* function) -> bool;

}
