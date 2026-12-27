# `checked-arithmetic`

An opt-in flag, `-checked-arithmetic`, off by default
([`LANGUAGE.md` "Safety checks"](../LANGUAGE.md#safety-checks)).

## What it enables

Integer `+`, `-`, `*`, `/`, `%`, unary `-`, `+=`, `-=`, `*=`, `/=`, `%=`, `++`
and `--` are checked for overflow at run time, the shifts `<<`, `>>`, `<<=`
and `>>=` for a count out of range, and a conversion `T(x)` of a
floating-point or integer value to an integer type for a value out of range. Every such
operator lowers to a
helper, and the helper's overload on the operands' Cpp1 types decides: two
integers are checked, and any other operands, a `double`, a `std::string`, a
stream or a type with operator functions, get the plain operator.
They lower to the `cpp2::checked_*` helpers of `runtime/cpp2checked.h`, which compute the same result as the plain operator
and report a violation of the `cpp2::arithmetic_safety` contract group when
the mathematical result does not fit the result type. The default handler
prints a message and terminates.

Unsigned arithmetic is checked too: `stop - start` with `stop < start` is a
violation, not a wrap. Arithmetic meant to wrap, such as a hash, calls
`wrapping_add`, `wrapping_sub` or `wrapping_mul`, written as a function or
with UFCS: `h.wrapping_mul(p)`.

## Why it is useful

Signed overflow is undefined behavior in C++, and unsigned wraparound is
defined but is almost always a bug where it happens by accident: an elapsed
time or a size difference that should have been small becomes about four
billion. Cpp2 already checks subscripts, null dereferences and division by
zero by default. `-checked-arithmetic` adds the remaining common arithmetic error,
including `MIN / -1`, which is undefined behavior in C++ and traps on x86, and
the other operations whose undefined behavior depends only on their operand
values: a shift by a negative count or one not less than the width, and
`int(d)` of a `d` that `int` cannot hold.

Checking unsigned arithmetic is deliberate, as in Rust's debug builds. Code
that relies on wraparound says so with a `wrapping_*` call, which also
documents the intent for the reader.

The costs:

- a branch on each checked operation (GCC's and Clang's
  `__builtin_*_overflow`, or portable checks elsewhere);
- existing code that wraps on purpose terminates until it uses `wrapping_*`.

Arithmetic inside an `unsafe` block keeps the plain operator. A chain of
literals such as `2 + 3` is a constant and is left to the Cpp1 compiler, and
so are a negated literal `-1`, arithmetic in a type or a `requires` clause,
as `C<k + 1>`, where overflow is already an error, and the pattern of a pack
expansion, as `g(1 + xs...)`.

## Prior art

- **Rust** panics on integer overflow when `overflow-checks` is on, the
  default for debug builds, and wraps otherwise (RFC 560). It offers
  `wrapping_add`, `wrapping_sub` and `wrapping_mul` methods, along with
  `checked_*`, `saturating_*` and `overflowing_*`. `-checked-arithmetic`
  checks in every build and borrows the `wrapping_*` names and their UFCS
  spelling.
- **Swift** traps on overflow of `+`, `-` and `*` in normal builds and
  provides the wrapping operators `&+`, `&-` and `&*`. `-checked-arithmetic` uses
  functions instead of new operators.
- **C#** has `checked` and `unchecked` expressions and blocks, and a
  project-wide setting, that make integer overflow throw
  `OverflowException`. `-checked-arithmetic` is per translation unit, with
  `unsafe { }` as the unchecked block.
- **Rust** also panics on a shift count not less than the width in debug
  builds, and does not check the bits a left shift drops; its `as` from a
  float to an integer saturates and maps NaN to 0, which is the result here
  after a handler that returns.
- **Zig** treats overflow as illegal behavior that is checked in its safe
  build modes and has wrapping operators `+%`, `-%` and `*%`.

## Example

```cpp
// Milliseconds from `start` to `stop` on a 32-bit clock.
elapsed: (start: u32, stop: u32) -> u32 = stop - start;

// The 32-bit FNV-1a hash, which wraps on purpose.
fnv1a: (s: std::string_view) -> u32 = {
    h: u32 = 2166136261;
    for s do (c) {
        h = (h ^ (c as u8)).wrapping_mul(16777619);
    }
    return h;
}

main: () = {
    std::cout << fnv1a("hello") << "\n";
    std::cout << elapsed(10, 25) << "\n";
    std::cout << elapsed(25, 10) << "\n";
}
```

It lowers to:

```cpp
#include "cpp2checked.h"
// ...
[[nodiscard]] auto elapsed(cpp2::impl::in<unsigned int> start, cpp2::impl::in<unsigned int> stop) -> unsigned int { return cpp2::checked_sub(stop, start); }
// ...
        h = cpp2::wrapping_mul((h ^ (cpp2::impl::as_<cpp2::u8>(c))), 16777619);
```

The third call is reported, and the program stops:

```
1335831723
15
ca.cpp2(2) unsigned int elapsed(cpp2::impl::in<unsigned int>, cpp2::impl::in<unsigned int>): Arithmetic safety violation: integer subtraction overflow
```

Without the flag, with the hash written `h = (h ^ (c as u8)) * 16777619;`,
the last line silently prints `4294967281`. With the flag, that
spelling of the hash is reported on the first character:

```
p2.cpp2(8) unsigned int fnv1a(cpp2::impl::in<std::basic_string_view<char> >): Arithmetic safety violation: integer multiplication overflow
```

## Rules and diagnostics

- Every arithmetic operator lowers to its helper, whatever its operands:
  `a + b` is `cpp2::checked_add(a, b)`, `-a` is `cpp2::checked_neg(a)`,
  `x += a` is `cpp2::checked_add_assign(x, a)` and `x++` is
  `cpp2::checked_increment(x)`. The helper checks when both operands are
  integers, after `std::remove_cvref`, and otherwise returns the plain
  operator's result, so an enum, a pointer, a `double` or a class's
  operator function is unchanged. The typed checks read the helper as the
  operator: as the operator function it calls on a class, which
  `exclusivity` checks, or as the built-in operator. A bit-field cannot be the operand of a
  compound assignment, `++` or `--`, because the helper binds a reference to
  it.
- `a + b - c` folds from the left: `cpp2::checked_sub(cpp2::checked_add(a, b),
  c)`.
- `/` and `%` lower to `cpp2::checked_div` and `cpp2::checked_mod`, and `/=`
  and `%=` to `cpp2::checked_div_assign` and `cpp2::checked_mod_assign`,
  which report `MIN / -1` and `MIN % -1` of a signed result type, whose
  quotient does not fit it, and a result that is not the mathematical
  quotient or remainder because the usual arithmetic conversions make a
  negative operand unsigned: `-6 / 2u` (not 2147483645) and `5u % -1`
  (not 5), while `-6 % 2u` is 0 either way. The division-by-zero check is kept around the
  divisor, so `a / b` is `cpp2::checked_div(a, CPP2_ASSERT_NOT_ZERO_OP(
  CPP2_TYPEOF(a),/,b))`; `-no-div-zero-checks` removes only that check.
- `a << n` is `cpp2::checked_shift(a) << n`, and `>>` likewise; `a << b >> c`
  is `cpp2::checked_shift(cpp2::checked_shift(a) << b) >> c`. For an integer
  `a`, `cpp2::checked_shift` returns its promoted value in a
  `cpp2::checked_shift_operand`, whose `<<` and `>>` by an integer report a
  count that is negative or not less than the width of the promoted type;
  any other `a`, such as a stream, is passed on unchanged, so
  `std::cout << x << std::endl` and `words >> a` call the stream's operators.
  A shift by a literal count, `x << 3` or `std::cout << "\n"`, is not
  wrapped: Clang reports a constant count out of range, which is an error on
  a Cpp2 line ([LANGUAGE.md, Safety checks](../LANGUAGE.md#safety-checks)).
  `x <<= n` and `x >>= n` are `cpp2::checked_shl_assign(x, n)` and
  `cpp2::checked_shr_assign(x, n)`, which check the count against `x`'s
  promoted type. Only the count is checked: shifting a negative value, and
  the bits a left shift drops, are defined since C++20 and are the usual
  bit operations, so `1 << 31` is `MIN` and a rotation needs no
  `wrapping_*`.
- `T(x)` and `x.T()` that convert by `static_cast`
  ([LANGUAGE.md, Expressions](../LANGUAGE.md#expressions)) are
  `static_cast<T>(cpp2::checked_conversion<T>(x))`. When `T` is an integer
  type other than `bool` and `x` is floating-point, the helper converts and
  reports a value whose truncation `T` cannot hold, a NaN or an infinity;
  when `x` is an integer other than a `bool`, it reports a value `T` cannot
  hold, as `std::in_range<T>(x)` decides, so `int(n)` of an `i64 n` is
  checked, and then converts as `static_cast` does. When `T` is an
  enumeration and `x` an integer, it reports a value that is not one of
  `T`'s: one its fixed underlying type cannot hold, or for an unfixed one a
  value outside the smallest bit-field that holds its enumerators
  ([dcl.enum]), whose conversion is undefined; after a handler that
  returns, the result is `T`'s value 0. It finds that range from the values
  whose conversion is a constant, so a compiler that does not diagnose an
  out-of-range one in a constant expression, as GCC, checks only the
  underlying type. Only an enumeration a Cpp1 line of the translation
  declares converts by `static_cast`; one a header declares keeps the
  functional cast, which converts the same way, unchecked. Otherwise it
  returns `x` unchanged. A literal argument, `int(2.5)`, is a
  constant, which the conversion check reports at compile time, and keeps
  the plain `static_cast`. An implicit floating-to-integer conversion, in
  an initialization, an assignment `i = d`, an argument or a return, is an
  error with or without the flag; write `int(d)`, which is checked.
- The result type is the plain operator's type after the usual arithmetic
  conversions. A compound assignment, `++` or `--` checks against the type
  of the object it stores to, so `c: i8 = 127; c++;` and
  `c: i8 = -128; c /= m;` with `m: i32 = -1` are violations.
- `wrapping_add`, `wrapping_sub` and `wrapping_mul` return the plain
  operator's result modulo 2^N in that same type, so for `n: u8 = 200`,
  `wrapping_mul(n, n)` is `40000` (an `int`). They are support names, like
  `unchecked_div`, and lower to `cpp2::wrapping_*`, also when called with
  UFCS, with or without `-checked-arithmetic`, so code that wraps on purpose
  compiles either way (`wrapping_functions` port).
- Code in an `unsafe` block ([`unsafe`](unsafe.md)) uses the
  plain operators. The block turns off the checks that the `-no-*-checks`
  flags turn off, and checked arithmetic as well. No command-line flag
  turns off checked arithmetic alone.
- A run-time violation reports `integer addition overflow`,
  `integer subtraction overflow`, `integer multiplication overflow`,
  `integer division overflow`, `integer remainder overflow`,
  `integer negation overflow`,
  `integer shift count is negative or not less than the width` or
  `integer conversion out of range`,
  `floating-point to integer conversion out of range`,
  `conversion to an enumeration out of range` through
  `cpp2::arithmetic_safety`. After a handler that returns, the result is the
  wrapped value: `MIN` for `MIN / -1`, `0` for `MIN % -1`; a shift uses the
  count modulo the width, a conversion from floating point saturates to
  `T`'s minimum or maximum, or is 0 for a NaN, one from an integer wraps, as
  `static_cast` does, and one to an enumeration is 0. The
  translator adds no diagnostics.

Implementation: `src/cpp1_expression_renderer.cpp` (`render_checked_arithmetic`,
`render_checked_shift`, `checked_conversion`, `wrapping_names`),
`src/include_policy.cpp`, `src/lowering.cpp`, `src/emitter.cpp`,
`runtime/cpp2checked.h` and `src/clang/idioms.cpp` (`checked_operator`, which
binds a helper call as its operator).

Tests:
[`checked_arithmetic.cpp2`](../../tests/ports/safety/checked_arithmetic.cpp2),
[`checked_arithmetic_wrapping.cpp2`](../../tests/ports/safety/checked_arithmetic_wrapping.cpp2),
[`checked_arithmetic_division.cpp2`](../../tests/ports/safety/checked_arithmetic_division.cpp2),
[`checked_arithmetic_shift.cpp2`](../../tests/ports/safety/checked_arithmetic_shift.cpp2),
[`checked_arithmetic_quantity.cpp2`](../../tests/ports/experiments/checked_arithmetic_quantity.cpp2),
[`exclusivity_checked_arithmetic_error.cpp2`](../../tests/ports/experiments/exclusivity_checked_arithmetic_error.cpp2),
[`checked_arithmetic_test.cpp`](../../tests/unit/checked_arithmetic_test.cpp).
