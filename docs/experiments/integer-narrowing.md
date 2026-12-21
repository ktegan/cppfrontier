# `integer-narrowing`

Enable with `-experiment=integer-narrowing`.
Explores: [`LANGUAGE.md` Safety checks](../LANGUAGE.md#safety-checks),
implicit conversions outside initialization.

## What it enables

A typed check that rejects an implicit integer conversion that can lose a
value, in an assignment, a compound assignment, an argument or a return on
a Cpp2 line. These are the conversions that a braced initialization
rejects, so `i = n` is rejected for the same `n` as `i: int = n`. A
conversion can lose a value when the target type cannot hold every value of
the source type:

- to a narrower type of the same signedness, `int` from `i64`;
- from a signed type to an unsigned one, `std::size_t` from `int`;
- from an unsigned type to a signed one that is not wider, `int` from `u32`.

An unscoped enumeration without a fixed underlying type holds the values of
the smallest bit-field that holds its enumerators ([dcl.enum]), not all of
its underlying type's, so `return c` to an `int` of an
`enum color { red, green }`, whose underlying type may be `unsigned int`,
is not reported.

A constant that the target holds, as `i = N` for `N: i64 == 5`, is not
reported, nor is an explicit conversion, `int(n)` or
`unchecked_narrow<int>(n)`. The code is `narrowing-assignment`, which
reports a floating-point value converted to an integer implicitly by
default; the experiment extends that rule from floating-point sources to
integer ones. It only adds diagnostics; the Cpp1 is unchanged.

## Why it is useful

C++ converts between integer types silently outside a braced
initialization. A `std::ptrdiff_t` stored in an `int` keeps only its low
bits, and a negative `int` passed as a `std::size_t` becomes a value near
2^64. Neither is undefined behavior, but the result is rarely the intended
one, and the error shows far from the conversion. Cpp2 already rejects
narrowing in `x: T = v`, and `as` rejects a narrowing cast; the experiment
makes `x = v`, `f(v)` and `return v` agree with them.

The cost is an edit at each conversion the program means: an `int` that
receives an `ssize()`, or a signed count passed to a standard function that
takes a `std::size_t`. In the port and upstream corpus about one file in
twenty has such a conversion.

## Prior art

- **C++ braced initialization** (`[dcl.init.list]`) rejects exactly these
  conversions, and a constant that fits, in `T{v}`; the experiment applies
  the rule outside initialization.
- **The C++ Core Guidelines** (ES.46, "Avoid lossy (narrowing, truncating)
  arithmetic conversions") and P3081's profile rules 7.1 and 7.2 reject
  narrowing and sign conversions; `gsl::narrow` checks one at run time and
  `gsl::narrow_cast` states it, as `T(x)` and `unchecked_narrow` do here.
- **Rust** and **Swift** have no implicit integer conversions at all;
  `as`, `try_from` and `Int(truncatingIfNeeded:)` spell each one.
- **GCC's and Clang's `-Wconversion` and `-Wsign-conversion`** warn about
  the same conversions in all code, operands of arithmetic included.

## Example

```cpp
count: (v: std::vector<int>) -> int = {
    n := v.ssize();
    return n;
}

main: () -> int = {
    v: std::vector<int> = (1, 2, 3);
    i: int = count(v);
    v.reserve(i);
    return int(v.ssize()) - i;
}
```

With the flag:

```
nn.cpp2:3:12: error: 'n' is of type i64, so converting it to integer type int implicitly narrows - write 'int(n)', which -checked-arithmetic checks, or 'unchecked_narrow<int>(n)' [narrowing-assignment]
nn.cpp2:9:15: error: 'i' is of type int, so converting it to integer type std::size_t implicitly narrows - write 'std::size_t(i)', which -checked-arithmetic checks, or 'unchecked_narrow<std::size_t>(i)' [narrowing-assignment]
```

`return int(n);` and `v.reserve(std::size_t(i));` are accepted.

## Rules and diagnostics

- `narrowing-assignment`: on a Cpp2 line, the value of an assignment's
  right side, an argument (also through UFCS, of a Cpp1 function's
  parameter) or a returned value is converted implicitly from an integer
  type to one that cannot hold all of its values, in a function or in a
  template's instantiation; or a compound assignment, `i += n`, converts its
  result, of the type the usual arithmetic conversions give its operands,
  to such a type, as `c += 1` does for `c: i8`, whose result is an `int`.
  The message names both types, the source's without its aliases (an
  `ssize()` is an `i64`), and suggests `T(x)` or `unchecked_narrow<T>(x)`.
- A constant that the target type holds is not reported. A literal is
  checked by its value instead (`LANGUAGE.md` Literal assignments).
- The operands of an arithmetic, bitwise, comparison or conditional
  operator are not checked: their usual arithmetic conversions, as of `n`
  to `std::size_t` in `v.size() - n`, are not a value's conversion to where
  it is stored, and the operator's result is checked where it goes.
- With `-checked-arithmetic`, `+=`, `-=`, `*=`, `/=`, `%=`,
  `<<=` and `>>=` of two integers are `cpp2::checked_*_assign` helpers,
  which decide their store, so they are not reported here: the arithmetic
  ones report a result that the object cannot hold at run time, and the
  shifts store the bits as a shift does. `&=`, `|=` and `^=`, and
  `c = c << 2`, are still reported.
- `T(x)` and `x.T()` convert explicitly, and
  `-checked-arithmetic` reports at run time a value that `T`
  cannot hold, as it does a floating-point one; the message says so.
- A conversion to `bool`, a braced initialization (rejected by default,
  `narrowing-conversion`), a conversion inside a standard function, as
  `v.emplace_back(n)` makes, and a Cpp1 line are not reported.
- The check needs Clang's types: `-translate-only` skips it.

Full entry: [`docs/EXPERIMENTS.md`](../EXPERIMENTS.md#current-experiments).

Tests: [`integer_narrowing_error.cpp2`](../../tests/ports/experiments/integer_narrowing_error.cpp2),
[`experiment_integer_narrowing_test.cpp`](../../tests/unit/experiment_integer_narrowing_test.cpp).
