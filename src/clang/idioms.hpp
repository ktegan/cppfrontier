#pragma once

#include <clang/AST/ASTContext.h>
#include <clang/AST/Expr.h>
#include <clang/AST/ExprCXX.h>

#include <cppfrontier/lowered.hpp>

#include <map>
#include <optional>
#include <string>
#include <vector>

// Decoders of the idioms that lowering writes for Cpp2 constructs, which
// Clang's AST shows only as the runtime's machinery: a CPP2_UFCS call, an
// inspect's immediately called lambda, `is` and `as` as calls of the
// runtime's functions, `cpp2::impl::braced<T>(x)` as `T{x}`, a
// constructor's `x = a;` as a member initializer, a non-type template
// parameter's value, and a capture `x$` as the lambda's `_N`. A `cpp2::move(x)` or `CPP2_FORWARD(x)` is seen through.

namespace cppfrontier::idioms {

// `value` without implicit nodes, parentheses and temporaries.
[[nodiscard]] auto strip(const clang::Expr* value) -> const clang::Expr*;

// The expression a call calls: the object, for a call of its `operator()`.
[[nodiscard]] auto called(const clang::CallExpr* call) -> const clang::Expr*;

// `x` of `cpp2::move(x)`, `std::move(x)` or `CPP2_FORWARD(x)`, or null.
[[nodiscard]] auto moved_operand(const clang::Expr* value) -> const clang::Expr*;

// The location of the name that `callee` is spelled with, through a move.
[[nodiscard]] auto head_location(const clang::Expr* callee) -> clang::SourceLocation;

// CPP2_UFCS(f)(obj)(args...): the call of the receiver `CPP2_UFCS(f)(obj)`
// with the arguments is the call of `f`; `function` is the ufcs_function
// that CPP2_UFCS(f) makes, or the `__cpp2_ufcs_f` constant that
// CPP2_UFCS_NONLOCAL's lowering at namespace scope names. A call that names
// functions its scope hides is `[&]() { using N::f; return CPP2_UFCS(f); }()(obj)(args...)`.
struct ufcs_parts final {
    const clang::CallExpr* receiver = nullptr;
    const clang::Expr* function = nullptr;
};

class ufcs_decoder final {
public:
    explicit ufcs_decoder(clang::ASTContext& context);

    // The parts of `call` when it is the outer call of the idiom.
    [[nodiscard]] auto parts(const clang::CallExpr* call) const -> std::optional<ufcs_parts>;
    // Whether `value` is a ufcs_function or `__cpp2_ufcs_f`, the inner half of the idiom.
    [[nodiscard]] auto is_function(const clang::Expr* value) const -> bool;
    // Whether the outermost macro expansion at `location` is a CPP2_UFCS one.
    [[nodiscard]] auto in_macro(clang::SourceLocation location) const -> bool;
    // The spelling location of the function name that a UFCS call spells, in
    // the file the call is written in; invalid if not found.
    [[nodiscard]] auto name_location(const ufcs_parts& parts) const -> clang::SourceLocation;

    enum class form : std::uint8_t { member, free, member_callable, operator_ };
    struct target final {
        // Null when the call is dependent or not decoded; `failure` says why.
        const clang::FunctionDecl* function = nullptr;
        // The call of the function in the lambda.
        const clang::CallExpr* call = nullptr;
        form how = form::free;
        // The callable data member a `member_callable` call calls.
        std::string member;
        std::string failure;
    };
    // The function the call reached in its instantiation: the receiver's
    // `operator()` returns a call of the lambda, whose taken `if constexpr`
    // branch returns the call of the function.
    [[nodiscard]] auto decode(const clang::CallExpr* call) const -> target;

private:
    // The offset of `location`'s spelling in `file`.
    [[nodiscard]] auto offset_in(clang::FileID file, clang::SourceLocation location) const
        -> std::optional<unsigned>;

    clang::ASTContext& context_;
    const clang::SourceManager& sources_;
};

// An argument of a UFCS call as written, and what the function's call in the
// idiom's lambda passes for it, to its parameter `index`; none for the
// object of a member function.
struct ufcs_argument final {
    const clang::Expr* written = nullptr;
    const clang::Expr* passed = nullptr;
    std::optional<unsigned> index;
};

// The arguments of the UFCS call `call`, whose function `inner` calls (`ufcs_decoder::target`).
[[nodiscard]] auto ufcs_arguments(const clang::CallExpr* call, const clang::CallExpr* inner) -> std::vector<ufcs_argument>;

// The lambda of an inspect, `[&](decltype((x))&& __cpp2_expr) -> T {...}(x)`,
// or `[&]() -> T {...}()` for a type's, that `call` calls, or null.
[[nodiscard]] auto inspect_lambda(const clang::CallExpr* call) -> const clang::LambdaExpr*;

// Whether `function` is the runtime's `is`, `as`, `as_`, `is_value` or `type_is`.
[[nodiscard]] auto is_as_function(const clang::FunctionDecl* function) -> bool;

// Whether `function` makes the value that a pattern binds from its subject:
// the runtime's `bound_value`, or `as` for a declaration `n := x as T`.
auto is_binding_function(const clang::FunctionDecl* function) -> bool;

// The construction that `cpp2::impl::braced<T>(x)`, which `value` is,
// runs in its instantiation, `T{x}` or `T(x)`; null for another value or a
// reference `T`.
[[nodiscard]] auto braced_construction(const clang::Expr* value) -> const clang::CXXConstructExpr*;

// Whether `function` is a step of the runtime's checked subscript:
// `in_bounds_subscript::operator[]` or `assert_in_bounds`.
[[nodiscard]] auto subscript_step(const clang::FunctionDecl* function) -> bool;

// The `operator[]` that a checked subscript calls: `in_bounds(x)[i]`, which
// `CPP2_ASSERT_IN_BOUNDS(x, i)` is, or `assert_in_bounds<i>(x)`. Null for a
// built-in subscript, a dependent one, or another call.
[[nodiscard]] auto checked_subscript(const clang::CallExpr* call) -> const clang::FunctionDecl*;

// Whether `call` calls one of `runtime/cpp2checked.h`'s arithmetic helpers,
// `cpp2::checked_add` and the like, or an operator of `checked_shift_operand`,
// which checked-arithmetic lowers the operators to. `target` is then the operator function that the helper's
// plain operator calls on operands other than integers, or null.
[[nodiscard]] auto checked_operator(const clang::CallExpr* call, const clang::FunctionDecl*& target) -> bool;

// The member that a constructor's written initializer, lowered from `x = a;`, initializes.
[[nodiscard]] auto initialized_member(const clang::CXXCtorInitializer* initializer) -> const clang::FieldDecl*;

// The value a non-type template parameter has in an instantiation, if an integer.
[[nodiscard]] auto template_parameter_value(const clang::SubstNonTypeTemplateParmExpr* value,
                                            const clang::ASTContext& context) -> std::optional<std::string>;

}
