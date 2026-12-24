# A place to try language ideas

cppfrontier is built for experimenting with the language. Each new idea is
switched on by its own flag, `-experiment=name`, so it never changes the
default language, and each has a page with its motivation, prior art, rules
and examples.

## Example

Three experiments in one program: `?` returns early with the error of a
failed `std::expected`, `defer` runs code when the block ends, and
`for ... yield` is a lazy view.

```cpp
#include <expected>
#include <iostream>
#include <string>
#include <vector>

parse: (text: std::string) -> std::expected<int, std::string> = {
    if text.empty() || text.find_first_not_of("0123456789") != std::string::npos {
        return std::unexpected("not a number: " + text);
    }
    return std::stoi(text);
}

add: (a: std::string, b: std::string) -> std::expected<int, std::string> = {
    defer std::cout << "added " << a << " and " << b << "\n";
    return parse(a)? + parse(b)?;
}

main: () = {
    std::cout << add("2", "40").value() << "\n";
    std::cout << add("2", "x").error() << "\n";

    numbers: std::vector<int> = (1, 2, 3, 4, 5, 6);
    for (for numbers do (n) if n % 2 == 0 yield n * n) do (square) { std::cout << square << " "; }
    std::cout << "\n";
}
```

```sh
cppfrontier -experiment=try-operator -experiment=defer -experiment=comprehension -exe demo demo.cpp2
```

```
added 2 and 40
42
added 2 and x
not a number: x
4 16 36 
```

An experiment can add checks as well as syntax. A `@linear` value must be used
up exactly once on every path:

```cpp
#include <iostream>

Transaction: @linear<"commit or roll back the transaction"> type = {
    commit:   (move this) = { std::cout << "commit\n"; }
    rollback: (move this) = { std::cout << "rollback\n"; }
}

transfer: (amount: int, balance: int) = {
    t: Transaction = ();
    if amount <= balance { t.commit(); }
}
```

```
9:5: error: Transaction t is not consumed on every path - commit or roll back the transaction
```

## The experiments

| Name | What it adds |
|---|---|
| [`trait`](../experiments/trait.md) | Rust-style traits ([introduction](traits.md)) |
| [`try-operator`](../experiments/try-operator.md) | `e?`, which unwraps a `std::expected` or `std::optional` or returns its failure |
| [`typed-throws`](../experiments/typed-throws.md) | `throws(E)`: the one error type a function can fail with |
| [`checked-noexcept`](../experiments/checked-noexcept.md) | `noexcept` that the compiler verifies |
| [`defer`](../experiments/defer.md) | code that runs when the block exits |
| [`linear`](../experiments/linear.md) | values that must be used up exactly once |
| [`exclusivity`](../experiments/exclusivity.md) | an error when a call changes an object that another argument reads |
| [`newtype`](../experiments/newtype.md) | distinct types over one representation, quantities and units |
| [`delegate`](../experiments/delegate.md) | forwarding a member's functions |
| [`interface-defaults`](../experiments/interface-defaults.md) | interface functions with a default body |
| [`comprehension`](../experiments/comprehension.md) | `for x do (y) if ... yield ...` |
| [`type-operators`](../experiments/type-operators.md) | `int \| std::string` as a type, and `A & B` in constraints |
| [`lazy`](../experiments/lazy.md) | objects initialized at their first use |
| [`integer-narrowing`](../experiments/integer-narrowing.md) | an error for an integer conversion that can lose a value |
| [`owning-last-use`](../experiments/owning-last-use.md) | a more cautious rule for moving at the last use |

## Add your own

1. Add a line with its name and description to the table in
   `include/cppfrontier/experiments.hpp`. The command line and the language
   server read it from there.
2. Put the logic in a file of its own and call it where
   `options.experiments.enabled("your-name")`. A misspelled name does not
   compile.
3. Add a small program that shows it to `tests/ports/experiments/`, with
   the output you expect.

A metafunction works on the parsed program and needs no parsing changes, and
a check can ask Clang for exact types, so many ideas need no change
to the rest of the translator. [How it works](../HOW_IT_WORKS.md) shows where
each kind of change belongs, and
[Adding one](../EXPERIMENTS.md#adding-one) has the full steps.
