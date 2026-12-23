# `checked-noexcept`

Enable with `-experiment=checked-noexcept`.
Explores: a new feature.

## What it enables

`noexcept` after a function's parameters, where `throws` goes, declares that
no exception leaves the function. The function is `noexcept` in Cpp1, and the
compiler checks its body: an expression that may throw, outside a `try` that
handles every exception, is an error.

## Why it is useful

In Cpp1, `noexcept` is a promise that nothing checks: when a function breaks
it, the program ends. Here a broken promise is an error at the expression that
breaks it, so a function that must not fail, such as one that restores a state
or runs in a callback of a C library, can be relied on. The promise is part of
the signature and is never inferred from the body, so a change to a body does
not change what callers may rely on. It also lets a Cpp2 type override a
noexcept Cpp1 function, such as `std::exception::what`.

## Prior art

- **C++** `noexcept` is unchecked, and `std::terminate` enforces it at run
  time. Its `noexcept(expression)` operator is the rule that this check uses.
- **Swift** functions do not throw unless declared `throws`, which the
  compiler checks, with `do`/`catch` as the way out.
- **Java** checks declared exception types, except for unchecked ones.
- **Rust** has no exceptions to declare; a panic in a function that may not
  unwind ends the program, as a contract violation handler that throws does
  here.

## Example

```cpp
#include <exception>
#include <iostream>
#include <string>
#include <vector>

parse_error: type = {
    this: std::exception = ();
    operator=: (out this) = { }
    what: (override this) noexcept -> *const char = "parse error";
}

// Subscripts and contracts are allowed.
sum: (v: std::vector<int>) noexcept -> int
    pre(!v.empty())
= {
    result := v[0];
    i := 1;
    while i < v.ssize() next i++ { result += v[i]; }
    return result;
}

// What may throw is handled.
length: (s: std::string) noexcept -> int = {
    try {
        quoted := "'" + s + "'";
        return cpp2::unchecked_narrow<int>(quoted.ssize());
    }
    catch (_) { return -1; }
}

main: () = {
    std::cout << sum(:std::vector = (1, 2, 3)) << " " << length("ab") << "\n";
    try { throw(parse_error()); }
    catch (e: std::exception) { std::cout << e.what() << "\n"; }
}
```

Run with
`cppfrontier -experiment=checked-noexcept example.cpp2 -o example.cpp`. Output:

```
6 4
parse error
```

Without its `try`, the body of `length` has two errors:

```
example.cpp2:25:23: error: 'std::operator+' may throw in a function declared 'noexcept' - handle what it throws in a 'try' with a 'catch (_)', or remove 'noexcept' [noexcept-throws]
example.cpp2:25:27: error: 'std::operator+' may throw in a function declared 'noexcept' - handle what it throws in a 'try' with a 'catch (_)', or remove 'noexcept' [noexcept-throws]
```

## Grammar

```
//G throws-specifier:
//G     'throws'
//G     'noexcept'
```

## Rules and diagnostics

- `noexcept-throws`: in a function declared `noexcept`, an expression that may
  throw. The rule is that of C++'s `noexcept` operator, applied to each
  expression that the body evaluates at run time:
  - a call of a function that is not declared noexcept, also through a
    pointer or a `std::function`, whatever its body does. A Cpp2 function
    that it calls is declared `noexcept` too, and so is a function expression.
    A Cpp1 function that is not declared noexcept, as `std::max` in
    libstdc++, counts as one that may throw;
  - a construction, copy, move, conversion or destruction by such a function,
    and `new`;
  - `throw`, and an `as` that may fail at run time.
- An expression in a `try` block with a `catch (_)` is not reported, but one
  in a handler is, and so is one in a `try` block whose handlers name types.
- Contracts are allowed. The report of a violation is not an expression that
  may throw, for a contract or for a check of a subscript, a null pointer or a
  division: when a violation handler throws in the function, the program ends
  (`std::terminate`), as in C++. The condition of a contract is code of the
  function, and is checked.
- A constructor's member initializers and the member defaults it uses are
  part of its body, and so are a `defer` and a postcondition.
- A function template is checked in each instantiation, so its promise may
  hold for one type and not for another. `noexcept` takes no condition:
  `noexcept(c)` is `noexcept-condition`.
- A function declares `throws` or `noexcept`, not both (`signature-order`).
  A destructor, move or swap function is noexcept in any case; declaring it
  `noexcept` has its body checked.
- A function type may be declared `noexcept`, `*(x: int) noexcept -> int`,
  and then points only to a noexcept function.
- An override of a noexcept function must be `noexcept` (`override-noexcept`).
- The check reads Clang's types, so with `-translate-only` it does not run.
- Without the experiment, `noexcept` is `experiment-form`, which names it.

Full entry: [`docs/EXPERIMENTS.md`](../EXPERIMENTS.md#current-experiments).

Tests: [`checked_noexcept.cpp2`](../../tests/ports/experiments/checked_noexcept.cpp2),
[`checked_noexcept_error.cpp2`](../../tests/ports/experiments/checked_noexcept_error.cpp2),
[`checked_noexcept_signature_error.cpp2`](../../tests/ports/experiments/checked_noexcept_signature_error.cpp2),
[`experiment_checked_noexcept_test.cpp`](../../tests/unit/experiment_checked_noexcept_test.cpp).
