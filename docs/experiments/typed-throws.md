# `typed-throws`

Enable with `-experiment=typed-throws`, which also enables
[`try-operator`](try-operator.md).
Explores: a new feature.

## What it enables

`throws(E)` after a function's parameters declares the one type of error that
the function reports. `f: () throws(E) -> T` returns a `std::expected<T, E>`,
and without `->` a `std::expected<void, E>`; that is also the type a Cpp1
caller sees. In its body, `return v;` returns the value `v` and `throw(e);`
returns the error `e`; no Cpp1 exception is thrown. A caller passes an error
on with `f()?`, tests the result, or ignores it with `_ = f();`. A call whose
error is ignored in any other way is an error.

## Why it is useful

A function that returns a `std::expected` says what can go wrong in its type,
but its body says `return std::unexpected(e);` for an error and `return {};`
for success without a value, and a call that ignores the error is at most a
warning. With `throws(E)` the body reads as one that throws, the signature
names the error, every place where a function can be left early is marked by
`return`, `throw` or `?`, and an error cannot be dropped by accident.

## Prior art

- **Swift's typed throws** (SE-0413) declare one error type,
  `func f() throws(E) -> T`; a call that may throw is marked `try`.
- **Mojo** declares one error type per function, `raises E`, and passes
  errors on without a mark at the call. Here the mark is `?`.
- **P0709**, "Zero-overhead deterministic exceptions" (Herb Sutter), returns
  errors as values through the return channel of a function declared `throws`.
- **Rust** returns `Result<T, E>` and passes errors on with `?`, converting
  them with `From`.

## Example

```cpp
#include <expected>
#include <iostream>
#include <string>

parse_error: type = {
    public what: std::string;
    operator=: (out this, w: std::string) = { what = w; }
    operator=: (out this, that) = { }
}

app_error: type = {
    public code: int;
    operator=: (implicit out this, e: parse_error) = { code = cpp2::unchecked_narrow<int>(e.what.ssize()); }
    operator=: (out this, that) = { }
}

parse: (s: std::string) throws(parse_error) -> int = {
    if s.empty() { throw(parse_error("empty")); }
    return cpp2::unchecked_narrow<int>(s.ssize());
}

// A parse_error converts to an app_error.
sum: (a: std::string, b: std::string) throws(app_error) -> int = parse(a)? + parse(b)?;

main: () = {
    std::cout << sum("ab", "cde").value() << "\n";
    std::cout << sum("ab", "").error().code << "\n";
}
```

Run with
`cppfrontier -experiment=typed-throws example.cpp2 -o example.cpp` and compile
as C++23. Output:

```
5
5
```

## Grammar

```
//G throws-specifier:
//G     'throws'
//G     'throws' '(' type-id ')'
```

## Rules and diagnostics

- `return v;` always returns a value, so a `std::expected` or
  `std::unexpected` returned where the function's `T` is another type is
  `typed-throws-return`: `return f();` is written `return f()?;`. In a
  function whose `T` is itself a `std::expected`, `return f();` returns it as
  the value. The check reads Clang's types, so with `-translate-only` it does
  not run.
- `return;` and the end of the body of a function without `->`, or declared
  `-> void`, return success. The expression body of such a function,
  `f: () throws(E) = g()?;`, is a statement: its value is not returned.
- `throw(e);` returns early, as `return` does, so the analyses treat it as
  one: an `out` parameter must be initialized before it, defers run on it,
  and a defer body may not hold it. `e` must convert to `E` implicitly, as
  the error of a `?` must; else the error is `return-conversion`, "the error
  type 'X' does not convert to 'E', the error type of this function". A Cpp2
  constructor from one value converts when it is declared `implicit`.
- In a `try` block, `throw(e);` is `typed-throws-try`, since the handlers
  would not catch what is returned. In a handler it is accepted, and turns an
  exception into an error. `throw;` rethrows the exception, and a function
  expression in the body has its own meaning of `throw`.
- A statement whose value is a `std::expected`, from any function, is
  `typed-throws-ignored`, also after Clang's types.
- With named return values, `f: () throws(E) -> (a: A, b: B)`, the value of a
  call is a `std::expected` of the values together: `f()?.a`. An early return
  of an error, by `throw(e);` or `?`, needs none of them initialized.
- A postcondition is checked only when the function returns a value: an
  early return of an error does not check it, as leaving by a Cpp1 exception
  does not. In a function that instead returns a `std::expected` by its
  return type, an error is a value like any other, and the postcondition is
  checked.
- A function type declares its error in the same place, `*(x: int) throws(E)
  -> int` or `std::function<(x: int) throws(E) -> void>`, and is the type of
  a function that returns the `std::expected`.
- `typed-throws-signature`: `throws(E)` cannot declare `main`, `operator=`
  (constructors, assignments and destructors), or a function or function type
  with a deduced or `forward` return, and `E` is one type other than `void`.
- `throws(E)` does not promise that no exception leaves the function: a Cpp1
  function that it calls may throw one, and the function is not `noexcept`.
- Without the experiment, `throws(E)` is `experiment-form`, which names it.

Full entry: [`docs/EXPERIMENTS.md`](../EXPERIMENTS.md#current-experiments).

Tests: [`typed_throws.cpp2`](../../tests/ports/experiments/typed_throws.cpp2),
[`typed_throws_postconditions.cpp2`](../../tests/ports/experiments/typed_throws_postconditions.cpp2),
[`typed_throws_members.cpp2`](../../tests/ports/experiments/typed_throws_members.cpp2),
[`typed_throws_error.cpp2`](../../tests/ports/experiments/typed_throws_error.cpp2),
[`typed_throws_signature_error.cpp2`](../../tests/ports/experiments/typed_throws_signature_error.cpp2),
[`experiment_typed_throws_test.cpp`](../../tests/unit/experiment_typed_throws_test.cpp).
