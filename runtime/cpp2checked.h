//  Checked integer arithmetic for the `checked-arithmetic` experiment.
//
//  The translator lowers every `+`, `-`, `*`, `/`, `%`, unary `-`, their
//  compound assignments, `++` and `--` to these helpers, which dispatch on the
//  operand types: an operand that is not of integer type, as a `double`, an
//  enumeration or a class, gets the plain operator.
//  On integers, `cpp2::checked_add(a, b)` and the other helpers below compute
//  the result in the type C++ gives `a + b` (the usual arithmetic conversions)
//  and report an `arithmetic_safety` contract violation when that result is
//  not the mathematical result of the operands, which does not fit the type:
//  for `/` and `%`, when the operands are `MIN` and `-1` of a signed type, or
//  a negative operand is converted to an unsigned type (division by zero is
//  checked separately).
//  The compound forms store into their first operand and check against its
//  type. `<<` and `>>` lower to `cpp2::checked_shift(a) << n`, which reports
//  a count `n` that is negative or not less than the width of `a`'s promoted
//  type, and `T(x)` to `static_cast<T>(cpp2::checked_conversion<T>(x))`,
//  which reports a floating-point `x` whose truncated value, or an integer
//  `x` whose value, an integer `T` cannot hold, or an integer `x` that is not
//  a value of an enumeration `T`. `cpp2::wrapping_add(a, b)` and the
//  other `wrapping_*` helpers compute the same type's result modulo 2^N, for
//  arithmetic that is meant to wrap.

#ifndef CPP2CHECKED_H_INCLUDED
#define CPP2CHECKED_H_INCLUDED

#include "cpp2util.h"

//  After cpp2util.h's `import std.compat;`, the standard headers are not included.
#if !defined(CPP2_IMPORT_STD) || !defined(__cpp_lib_modules)
#include <concepts>
#include <cstdint>
#include <limits>
#include <type_traits>
#include <utility>
#endif

//  The overflow builtins of GCC and Clang; defining CPP2_CHECKED_HAS_BUILTINS
//  as 0 selects the portable checks instead.
#ifndef CPP2_CHECKED_HAS_BUILTINS
    #if defined(__GNUC__) || defined(__clang__)
        #define CPP2_CHECKED_HAS_BUILTINS 1
    #else
        #define CPP2_CHECKED_HAS_BUILTINS 0
    #endif
#endif

namespace cpp2 {

auto inline arithmetic_safety = contract_group(
    [](CPP2_MESSAGE_PARAM msg CPP2_SOURCE_LOCATION_PARAM)noexcept {
        report_and_terminate("Arithmetic safety", msg CPP2_SOURCE_LOCATION_ARG);
    }
);

namespace impl {

//  Whether the helpers check `a op b`: both operands are of integer type.
template<typename A, typename B>
concept checked_operands = std::integral<std::remove_cvref_t<A>> && std::integral<std::remove_cvref_t<B>>;

//  The portable checks compute the mathematical result exactly, as a sign and
//  a magnitude, and then test whether it fits `R`.
struct exact final {
    bool negative = false;
    std::uintmax_t magnitude = 0;
    //  The magnitude overflowed `std::uintmax_t`.
    bool overflow = false;
};

template<std::integral T>
constexpr auto exact_of(T value) noexcept -> exact {
    if constexpr (std::is_signed_v<T>) {
        if (value < 0) return {true, std::uintmax_t{0} - static_cast<std::uintmax_t>(value)};
    }
    return {false, static_cast<std::uintmax_t>(value)};
}

constexpr auto exact_add(exact a, exact b) noexcept -> exact {
    if (a.negative == b.negative) {
        const auto sum = a.magnitude + b.magnitude;
        return {a.negative && sum != 0, sum, sum < a.magnitude};
    }
    if (a.magnitude >= b.magnitude) {
        return {a.negative && a.magnitude != b.magnitude, a.magnitude - b.magnitude};
    }
    return {b.negative, b.magnitude - a.magnitude};
}

constexpr auto exact_negate(exact a) noexcept -> exact {
    return {!a.negative && a.magnitude != 0, a.magnitude};
}

constexpr auto exact_mul(exact a, exact b) noexcept -> exact {
    const auto product = a.magnitude * b.magnitude;
    const auto overflow = a.magnitude != 0 && product / a.magnitude != b.magnitude;
    return {a.negative != b.negative && product != 0, product, overflow};
}

//  Stores `value` into `result` when it fits `R`; returns whether it does not.
template<std::integral R>
constexpr auto store_overflows(exact value, R& result) noexcept -> bool {
    using limits = std::numeric_limits<R>;
    if (value.overflow) return true;
    if (value.negative) {
        if constexpr (std::is_signed_v<R>) {
            if (value.magnitude > std::uintmax_t{0} - static_cast<std::uintmax_t>(limits::min())) {
                return true;
            }
            result = static_cast<R>(
                static_cast<std::intmax_t>(std::uintmax_t{0} - value.magnitude));
            return false;
        }
        return true;
    }
    if (value.magnitude > static_cast<std::uintmax_t>(limits::max())) return true;
    result = static_cast<R>(value.magnitude);
    return false;
}

//  Each `*_overflows` computes `a op b` into `result` and returns whether the
//  mathematical value does not fit `R`. The builtins take no `bool` result.

template<std::integral R, std::integral A, std::integral B>
constexpr auto add_overflows(A a, B b, R& result) noexcept -> bool {
#if CPP2_CHECKED_HAS_BUILTINS
    if constexpr (!std::same_as<R, bool>) return __builtin_add_overflow(a, b, &result);
#endif
    return store_overflows(exact_add(exact_of(a), exact_of(b)), result);
}

template<std::integral R, std::integral A, std::integral B>
constexpr auto sub_overflows(A a, B b, R& result) noexcept -> bool {
#if CPP2_CHECKED_HAS_BUILTINS
    if constexpr (!std::same_as<R, bool>) return __builtin_sub_overflow(a, b, &result);
#endif
    return store_overflows(exact_add(exact_of(a), exact_negate(exact_of(b))), result);
}

template<std::integral R, std::integral A, std::integral B>
constexpr auto mul_overflows(A a, B b, R& result) noexcept -> bool {
#if CPP2_CHECKED_HAS_BUILTINS
    if constexpr (!std::same_as<R, bool>) return __builtin_mul_overflow(a, b, &result);
#endif
    return store_overflows(exact_mul(exact_of(a), exact_of(b)), result);
}

//  Whether `a` and `b` are `MIN` and `-1` of a signed `R`, whose quotient
//  does not fit `R`.
template<std::integral R, std::integral A, std::integral B>
constexpr auto is_min_by_minus_one(A a, B b) noexcept -> bool {
    if constexpr (std::is_signed_v<R>) {
        return static_cast<R>(a) == std::numeric_limits<R>::min() && static_cast<R>(b) == R{-1};
    }
    return false;
}

//  Whether `value` is not `result`: it does not fit `R`, or is another value.
template<std::integral R>
constexpr auto differs(exact value, R result) noexcept -> bool {
    auto fitted = R{};
    return store_overflows(value, fitted) || fitted != result;
}

//  `a / b` and `a % b` into `result`, returning whether it is not the
//  mathematical quotient or remainder of `a` and `b`, truncated toward zero:
//  for `MIN` and `-1` of a signed `R`, whose result is then the wrapped
//  quotient `MIN` or the remainder `0`, and for a negative operand that the
//  usual arithmetic conversions convert to an unsigned `R`.
template<std::integral R, std::integral A, std::integral B>
constexpr auto div_overflows(A a, B b, R& result) noexcept -> bool {
    if (is_min_by_minus_one<R>(a, b)) {
        result = std::numeric_limits<R>::min();
        return true;
    }
    result = a / b;
    const auto x = exact_of(a), y = exact_of(b);
    const auto quotient = x.magnitude / y.magnitude;
    return differs(exact{x.negative != y.negative && quotient != 0, quotient}, result);
}

template<std::integral R, std::integral A, std::integral B>
constexpr auto mod_overflows(A a, B b, R& result) noexcept -> bool {
    if (is_min_by_minus_one<R>(a, b)) {
        result = 0;
        return true;
    }
    result = a % b;
    const auto x = exact_of(a);
    const auto remainder = x.magnitude % exact_of(b).magnitude;
    return differs(exact{x.negative && remainder != 0, remainder}, result);
}

} // namespace impl

template<std::integral A, std::integral B>
constexpr auto checked_add(A a, B b CPP2_SOURCE_LOCATION_PARAM_WITH_DEFAULT)
    -> decltype(a + b)
{
    auto result = decltype(a + b){};
    if (impl::add_overflows(a, b, result)) {
        arithmetic_safety.report_violation("integer addition overflow" CPP2_SOURCE_LOCATION_ARG);
    }
    return result;
}

template<std::integral A, std::integral B>
constexpr auto checked_sub(A a, B b CPP2_SOURCE_LOCATION_PARAM_WITH_DEFAULT)
    -> decltype(a - b)
{
    auto result = decltype(a - b){};
    if (impl::sub_overflows(a, b, result)) {
        arithmetic_safety.report_violation("integer subtraction overflow" CPP2_SOURCE_LOCATION_ARG);
    }
    return result;
}

template<std::integral A, std::integral B>
constexpr auto checked_mul(A a, B b CPP2_SOURCE_LOCATION_PARAM_WITH_DEFAULT)
    -> decltype(a * b)
{
    auto result = decltype(a * b){};
    if (impl::mul_overflows(a, b, result)) {
        arithmetic_safety.report_violation("integer multiplication overflow" CPP2_SOURCE_LOCATION_ARG);
    }
    return result;
}

//  `-a`, promoted as C++ promotes it; an unsigned operand overflows unless zero.
template<std::integral A>
constexpr auto checked_neg(A a CPP2_SOURCE_LOCATION_PARAM_WITH_DEFAULT) -> decltype(+a)
{
    auto result = decltype(+a){};
    if (impl::sub_overflows(0, a, result)) {
        arithmetic_safety.report_violation("integer negation overflow" CPP2_SOURCE_LOCATION_ARG);
    }
    return result;
}

template<std::integral A, std::integral B>
constexpr auto checked_div(A a, B b CPP2_SOURCE_LOCATION_PARAM_WITH_DEFAULT)
    -> decltype(a / b)
{
    auto result = decltype(a / b){};
    if (impl::div_overflows(a, b, result)) {
        arithmetic_safety.report_violation("integer division overflow" CPP2_SOURCE_LOCATION_ARG);
    }
    return result;
}

template<std::integral A, std::integral B>
constexpr auto checked_mod(A a, B b CPP2_SOURCE_LOCATION_PARAM_WITH_DEFAULT)
    -> decltype(a % b)
{
    auto result = decltype(a % b){};
    if (impl::mod_overflows(a, b, result)) {
        arithmetic_safety.report_violation("integer remainder overflow" CPP2_SOURCE_LOCATION_ARG);
    }
    return result;
}

template<std::integral A, std::integral B>
constexpr auto checked_add_assign(A& a, B b CPP2_SOURCE_LOCATION_PARAM_WITH_DEFAULT) -> A&
{
    if (impl::add_overflows(a, b, a)) {
        arithmetic_safety.report_violation("integer addition overflow" CPP2_SOURCE_LOCATION_ARG);
    }
    return a;
}

template<std::integral A, std::integral B>
constexpr auto checked_sub_assign(A& a, B b CPP2_SOURCE_LOCATION_PARAM_WITH_DEFAULT) -> A&
{
    if (impl::sub_overflows(a, b, a)) {
        arithmetic_safety.report_violation("integer subtraction overflow" CPP2_SOURCE_LOCATION_ARG);
    }
    return a;
}

template<std::integral A, std::integral B>
constexpr auto checked_mul_assign(A& a, B b CPP2_SOURCE_LOCATION_PARAM_WITH_DEFAULT) -> A&
{
    if (impl::mul_overflows(a, b, a)) {
        arithmetic_safety.report_violation("integer multiplication overflow" CPP2_SOURCE_LOCATION_ARG);
    }
    return a;
}

//  The quotient or remainder is computed in the type of `a / b` and checked
//  against `A` as it is stored.
template<std::integral A, std::integral B>
constexpr auto checked_div_assign(A& a, B b CPP2_SOURCE_LOCATION_PARAM_WITH_DEFAULT) -> A&
{
    auto result = decltype(a / b){};
    if (impl::div_overflows(a, b, result) || impl::store_overflows(impl::exact_of(result), a)) {
        arithmetic_safety.report_violation("integer division overflow" CPP2_SOURCE_LOCATION_ARG);
        a = static_cast<A>(result);
    }
    return a;
}

template<std::integral A, std::integral B>
constexpr auto checked_mod_assign(A& a, B b CPP2_SOURCE_LOCATION_PARAM_WITH_DEFAULT) -> A&
{
    auto result = decltype(a % b){};
    if (impl::mod_overflows(a, b, result) || impl::store_overflows(impl::exact_of(result), a)) {
        arithmetic_safety.report_violation("integer remainder overflow" CPP2_SOURCE_LOCATION_ARG);
        a = static_cast<A>(result);
    }
    return a;
}

//  Operands that are not both of integer type get the plain operator.
template<typename A, typename B> requires (!impl::checked_operands<A, B>)
constexpr auto checked_add(A&& a, B&& b) -> decltype(auto) { return std::forward<A>(a) + std::forward<B>(b); }
template<typename A, typename B> requires (!impl::checked_operands<A, B>)
constexpr auto checked_sub(A&& a, B&& b) -> decltype(auto) { return std::forward<A>(a) - std::forward<B>(b); }
template<typename A, typename B> requires (!impl::checked_operands<A, B>)
constexpr auto checked_mul(A&& a, B&& b) -> decltype(auto) { return std::forward<A>(a) * std::forward<B>(b); }
template<typename A, typename B> requires (!impl::checked_operands<A, B>)
constexpr auto checked_div(A&& a, B&& b) -> decltype(auto) { return std::forward<A>(a) / std::forward<B>(b); }
template<typename A, typename B> requires (!impl::checked_operands<A, B>)
constexpr auto checked_mod(A&& a, B&& b) -> decltype(auto) { return std::forward<A>(a) % std::forward<B>(b); }
template<typename A> requires (!std::integral<std::remove_cvref_t<A>>)
constexpr auto checked_neg(A&& a) -> decltype(auto) { return -std::forward<A>(a); }
template<typename A, typename B> requires (!impl::checked_operands<A, B>)
constexpr auto checked_add_assign(A&& a, B&& b) -> decltype(auto) { return std::forward<A>(a) += std::forward<B>(b); }
template<typename A, typename B> requires (!impl::checked_operands<A, B>)
constexpr auto checked_sub_assign(A&& a, B&& b) -> decltype(auto) { return std::forward<A>(a) -= std::forward<B>(b); }
template<typename A, typename B> requires (!impl::checked_operands<A, B>)
constexpr auto checked_mul_assign(A&& a, B&& b) -> decltype(auto) { return std::forward<A>(a) *= std::forward<B>(b); }
template<typename A, typename B> requires (!impl::checked_operands<A, B>)
constexpr auto checked_div_assign(A&& a, B&& b) -> decltype(auto) { return std::forward<A>(a) /= std::forward<B>(b); }
template<typename A, typename B> requires (!impl::checked_operands<A, B>)
constexpr auto checked_mod_assign(A&& a, B&& b) -> decltype(auto) { return std::forward<A>(a) %= std::forward<B>(b); }

//  `++a` and `--a`: on an integer, `a += 1` and `a -= 1` checked; else the plain operator.
template<std::integral A>
constexpr auto checked_increment(A& a CPP2_SOURCE_LOCATION_PARAM_WITH_DEFAULT) -> A&
{
    if (impl::add_overflows(a, 1, a)) {
        arithmetic_safety.report_violation("integer addition overflow" CPP2_SOURCE_LOCATION_ARG);
    }
    return a;
}

template<std::integral A>
constexpr auto checked_decrement(A& a CPP2_SOURCE_LOCATION_PARAM_WITH_DEFAULT) -> A&
{
    if (impl::sub_overflows(a, 1, a)) {
        arithmetic_safety.report_violation("integer subtraction overflow" CPP2_SOURCE_LOCATION_ARG);
    }
    return a;
}

template<typename A> requires (!std::integral<std::remove_cvref_t<A>>)
constexpr auto checked_increment(A&& a) -> decltype(auto) { return ++std::forward<A>(a); }
template<typename A> requires (!std::integral<std::remove_cvref_t<A>>)
constexpr auto checked_decrement(A&& a) -> decltype(auto) { return --std::forward<A>(a); }

namespace impl {

//  Whether `n` is a valid count for a shift of the promoted type `P`: at
//  least zero and less than its width.
template<std::integral P, std::integral B>
constexpr auto shift_count_fits(B n) noexcept -> bool {
    if constexpr (std::is_signed_v<B>) {
        if (n < 0) return false;
    }
    return static_cast<std::uintmax_t>(n) < static_cast<std::uintmax_t>(std::numeric_limits<std::make_unsigned_t<P>>::digits);
}

//  `n` as a count for a shift of `P`, reported when it is not valid; after a
//  handler that returns, it is `n` modulo the width.
template<std::integral P, std::integral B>
constexpr auto shift_count(B n CPP2_SOURCE_LOCATION_PARAM) -> B {
    if (shift_count_fits<P>(n)) return n;
    arithmetic_safety.report_violation("integer shift count is negative or not less than the width" CPP2_SOURCE_LOCATION_ARG);
    constexpr auto width = static_cast<std::uintmax_t>(std::numeric_limits<std::make_unsigned_t<P>>::digits);
    return static_cast<B>(static_cast<std::uintmax_t>(n) % width);
}

} // namespace impl

//  The left operand of a shift of an integer, `value` promoted: `<<` and `>>`
//  by an integer check the count; by another type they are the plain operator.
template<std::integral P>
struct checked_shift_operand final {
    P value;
#ifdef CPP2_USE_SOURCE_LOCATION
    std::source_location where;
#endif

    template<std::integral B>
    constexpr auto operator<<(B n) const -> P { return value << impl::shift_count<P>(n CPP2_SOURCE_LOCATION_ARG); }
    template<std::integral B>
    constexpr auto operator>>(B n) const -> P { return value >> impl::shift_count<P>(n CPP2_SOURCE_LOCATION_ARG); }
    template<typename B> requires (!std::integral<std::remove_cvref_t<B>>)
    constexpr auto operator<<(B&& n) const -> decltype(value << std::forward<B>(n)) { return value << std::forward<B>(n); }
    template<typename B> requires (!std::integral<std::remove_cvref_t<B>>)
    constexpr auto operator>>(B&& n) const -> decltype(value >> std::forward<B>(n)) { return value >> std::forward<B>(n); }
};

//  `cpp2::checked_shift(a) << n`: an integer `a` is a `checked_shift_operand`,
//  and any other operand, such as a stream, is passed on to the operator.
template<std::integral A>
constexpr auto checked_shift(A a CPP2_SOURCE_LOCATION_PARAM_WITH_DEFAULT) -> checked_shift_operand<decltype(+a)>
{
    return {+a CPP2_SOURCE_LOCATION_ARG};
}

template<typename A> requires (!std::integral<std::remove_cvref_t<A>>)
constexpr auto checked_shift(A&& a) -> A&& { return std::forward<A>(a); }

//  `a <<= n` and `a >>= n`: the count is checked against `a`'s promoted type,
//  and the result is stored as the plain operator stores it.
template<std::integral A, std::integral B>
constexpr auto checked_shl_assign(A& a, B n CPP2_SOURCE_LOCATION_PARAM_WITH_DEFAULT) -> A&
{
    return a <<= impl::shift_count<decltype(+a)>(n CPP2_SOURCE_LOCATION_ARG);
}

template<std::integral A, std::integral B>
constexpr auto checked_shr_assign(A& a, B n CPP2_SOURCE_LOCATION_PARAM_WITH_DEFAULT) -> A&
{
    return a >>= impl::shift_count<decltype(+a)>(n CPP2_SOURCE_LOCATION_ARG);
}

template<typename A, typename B> requires (!impl::checked_operands<A, B>)
constexpr auto checked_shl_assign(A&& a, B&& b) -> decltype(auto) { return std::forward<A>(a) <<= std::forward<B>(b); }
template<typename A, typename B> requires (!impl::checked_operands<A, B>)
constexpr auto checked_shr_assign(A&& a, B&& b) -> decltype(auto) { return std::forward<A>(a) >>= std::forward<B>(b); }

//  `T(x)`'s argument: a floating-point `x` converted to an integer `T` other
//  than `bool` is converted here, and reported when its truncated value does
//  not fit `T`, as a NaN or an infinity does not; after a handler that
//  returns, the result saturates: `T`'s minimum or maximum, or 0 for a NaN.
//  Any other `x` is passed on unchanged.
template<typename T, std::floating_point X>
    requires (std::integral<std::remove_cv_t<T>> && !std::same_as<std::remove_cv_t<T>, bool>)
constexpr auto checked_conversion(X x CPP2_SOURCE_LOCATION_PARAM_WITH_DEFAULT) -> std::remove_cv_t<T>
{
    using R = std::remove_cv_t<T>;
    using limits = std::numeric_limits<R>;
    //  Exclusive bounds: `max + 1` is a power of two, exact in X unless it
    //  overflows to infinity, and `min - 1` is exact unless X's spacing at
    //  `min` exceeds 1, in which case no X lies between `min - 1` and `min`.
    const auto high = static_cast<X>(limits::max() / 2 + 1) * 2;
    const auto low = static_cast<X>(limits::min());
    if ((low - 1 != low ? x > low - 1 : x >= low) && x < high) return static_cast<R>(x);
    arithmetic_safety.report_violation("floating-point to integer conversion out of range" CPP2_SOURCE_LOCATION_ARG);
    return x != x ? R{0} : x < 0 ? limits::min() : limits::max();
}

//  An integer `x` converted to an integer `T` other than `bool` is reported
//  when `T` cannot hold its value, as `std::in_range` decides, character types
//  included; after a handler that returns, the result is `static_cast<T>(x)`.
template<typename T, std::integral X>
    requires (std::integral<std::remove_cv_t<T>> && !std::same_as<std::remove_cv_t<T>, bool> &&
              !std::same_as<X, bool>)
constexpr auto checked_conversion(X x CPP2_SOURCE_LOCATION_PARAM_WITH_DEFAULT) -> std::remove_cv_t<T>
{
    using R = std::remove_cv_t<T>;
    using limits = std::numeric_limits<R>;
    auto fits = true;
    if constexpr (std::is_signed_v<X> == std::is_signed_v<R>) fits = x >= limits::min() && x <= limits::max();
    else if constexpr (std::is_signed_v<X>) fits = x >= 0 && static_cast<std::make_unsigned_t<X>>(x) <= limits::max();
    else fits = x <= static_cast<std::make_unsigned_t<R>>(limits::max());
    if (!fits) {
        arithmetic_safety.report_violation("integer conversion out of range" CPP2_SOURCE_LOCATION_ARG);
    }
    return static_cast<R>(x);
}

namespace impl {
//  Whether `static_cast<E>(V)` is a constant expression, which it is not for
//  a value outside an enumeration's values, whose conversion is undefined.
template<typename E, auto V>
concept enumeration_holds = requires { typename std::integral_constant<E, static_cast<E>(V)>; };

//  Whether the integer `x` is in [low, high], for `low <= 0 <= high`.
template<std::integral X>
constexpr auto in_range_of(X x, long long low, unsigned long long high) -> bool
{
    if constexpr (std::is_signed_v<X>) {
        if (x < 0) return x >= low;
    }
    return static_cast<unsigned long long>(x) <= high;
}
}

//  An integer `x` converted to an enumeration `T` is reported when it is not
//  a value of `T` ([dcl.enum]): one of its fixed underlying type, or else of
//  the smallest bit-field that holds its enumerators, found from the values
//  whose conversion is a constant (a compiler that does not diagnose such a
//  conversion, as GCC, checks only the underlying type). After a handler that
//  returns, the result is `T`'s value 0.
template<typename T, std::integral X>
    requires (std::is_enum_v<std::remove_cv_t<T>> && !std::same_as<X, bool>)
constexpr auto checked_conversion(X x CPP2_SOURCE_LOCATION_PARAM_WITH_DEFAULT) -> std::remove_cv_t<T>
{
    using E = std::remove_cv_t<T>;
    using U = std::numeric_limits<std::underlying_type_t<E>>;
    //  The values are [-2^M, 2^M - 1] or [0, 2^M - 1]: M counts the 2^K - 1
    //  that E holds, up to the underlying type's greatest value, beyond which
    //  the conversion wraps.
    constexpr auto bits = []<std::size_t... K>(std::index_sequence<K...>) {
        return (0 + ... + int{impl::enumeration_holds<E, (~0ull >> (63 - K))>});
    }(std::make_index_sequence<U::digits>{});
    constexpr auto greatest = bits == 0 ? 0ull : ~0ull >> (64 - bits);
    constexpr auto least = !impl::enumeration_holds<E, -1ll> ? 0ll
        : bits >= 63 ? std::numeric_limits<long long>::min() : -(1ll << bits);
    constexpr auto high = greatest < static_cast<unsigned long long>(U::max()) ? greatest
        : static_cast<unsigned long long>(U::max());
    constexpr auto low = least > static_cast<long long>(U::min()) ? least : static_cast<long long>(U::min());
    if (!impl::in_range_of(x, low, high)) {
        arithmetic_safety.report_violation("conversion to an enumeration out of range" CPP2_SOURCE_LOCATION_ARG);
        return E{};
    }
    return static_cast<E>(x);
}

template<typename T, typename X>
    requires (!(std::floating_point<std::remove_cvref_t<X>> ||
                (std::integral<std::remove_cvref_t<X>> && !std::same_as<std::remove_cvref_t<X>, bool>)) ||
              !(std::integral<std::remove_cv_t<T>> || std::is_enum_v<std::remove_cv_t<T>>) ||
              std::same_as<std::remove_cv_t<T>, bool> ||
              (std::is_enum_v<std::remove_cv_t<T>> && std::floating_point<std::remove_cvref_t<X>>))
constexpr auto checked_conversion(X&& x) -> X&& { return std::forward<X>(x); }

//  The result of `a op b` in R, modulo 2^N: computed in R's unsigned
//  counterpart, where wrapping is defined, and converted back.
template<std::integral A, std::integral B>
constexpr auto wrapping_add(A a, B b) noexcept -> decltype(a + b)
{
    using R = decltype(a + b);
    using U = std::make_unsigned_t<R>;
    return static_cast<R>(static_cast<U>(static_cast<R>(a)) + static_cast<U>(static_cast<R>(b)));
}

template<std::integral A, std::integral B>
constexpr auto wrapping_sub(A a, B b) noexcept -> decltype(a - b)
{
    using R = decltype(a - b);
    using U = std::make_unsigned_t<R>;
    return static_cast<R>(static_cast<U>(static_cast<R>(a)) - static_cast<U>(static_cast<R>(b)));
}

template<std::integral A, std::integral B>
constexpr auto wrapping_mul(A a, B b) noexcept -> decltype(a * b)
{
    using R = decltype(a * b);
    using U = std::make_unsigned_t<R>;
    return static_cast<R>(static_cast<U>(static_cast<R>(a)) * static_cast<U>(static_cast<R>(b)));
}

} // namespace cpp2

#endif
