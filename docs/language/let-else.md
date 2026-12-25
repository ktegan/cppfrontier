# `let-else`

Part of the default language ([`LANGUAGE.md` "Statements"](../LANGUAGE.md#statements)),
with no flag to turn it off.

## What it enables

A local declaration `name := value as T else { statements }` tests
`value is T`. When the test holds, it declares `name` for the rest of the
scope, as `name := value as T;` does; otherwise it runs the block, which must not complete
normally. With [`destructuring`](destructuring.md),
`(a, b) := value as T else { ... }` declares the elements of `value as T`.

## Why it is useful

Guard clauses are where most `optional`, `variant` and `@adt` checks live:
"if this is not a `T`, give up; otherwise carry on with it". Written with
`is` and `as` they repeat the test and the conversion, and written with an
`if` they nest the rest of the function. A let-else names the value once,
at the level of the code that uses it, and the translator checks that the
`else` path really leaves. The
[`try-operator`](../experiments/try-operator.md) experiment covers
propagating a failure; a let-else covers doing something else: return a
default, log and `continue` a loop, or throw.

## Prior art

- **Rust** `let PATTERN = value else { diverge };` (stable since 1.65)
  requires the `else` block to diverge, checked by the type system.
- **Swift** `guard let x = optional else { return }` and
  `guard case .some(let x) = value else { ... }` require the same.
- **Kotlin** `val x = y ?: return` is the expression form.

## Example

```cpp
#include <iostream>
#include <optional>
#include <stdexcept>
#include <string>
#include <variant>
#include <vector>

Shape: @adt type = {
    Circle: (r: double);
    Rect: (w: double, h: double);
}

width: (s: Shape) -> double = {
    (w, _) := s as Shape::Rect else { return 0.0; }
    return w;
}

number: (value: std::variant<int, std::string>) -> int = {
    n := value as int else { throw(std::invalid_argument("not a number")); }
    return n;
}

total: (values: std::vector<std::optional<int>>) -> int = {
    sum := 0;
    for values do (o) {
        n := o as int else { continue; }
        sum += n;
    }
    return sum;
}

main: () = {
    std::cout << width(Shape::Rect(2.5, 1.0)) << " " << width(Shape::Circle(1.0)) << "\n";
    std::cout << number(42) << "\n";
    values: std::vector<std::optional<int>> = (1, std::nullopt, 3);
    std::cout << total(values) << "\n";
}
```

Output:

```
2.5 0
42
4
```

## Lowering

The value is held in a reference, which keeps a temporary alive for the
rest of the scope, as does `auto&& __cpp2_let_L_C_root_n` for each temporary
it refers into, as `make()` in `make().get()`; the block runs unless it is a `T`, and the names are
objects initialized from `value as T`, forwarded, so moved from a temporary
or from a value at its last use:

```cpp
auto&& __cpp2_let_14_5 = s;
if (!cpp2::impl::is<Shape::Rect>(__cpp2_let_14_5)) {
    return 0.0;
}
[[maybe_unused]] auto [w, __cpp2_unused_14_9] = cpp2::impl::as_<Shape::Rect>(CPP2_FORWARD(__cpp2_let_14_5));
```

```cpp
for (auto const& o : values) {
    auto&& __cpp2_let_26_9 = o;
    if (!cpp2::impl::is<int>(__cpp2_let_26_9)) {
        continue;
    }
    auto n = cpp2::impl::as_<int>(CPP2_FORWARD(__cpp2_let_26_9));
    sum += cpp2::move(n);
}
```

## Grammar

```
statement:
    ...
    let-else-declaration                                         // added

let-else-declaration:
    identifier ':=' let-else-value 'else' compound-statement
    destructuring-names ':=' let-else-value 'else' compound-statement

let-else-value:
    prefix-expression 'as' type-id
```

`destructuring-names` is the [`destructuring`](destructuring.md) name list
`'(' name ',' name ... ')'`. No `;` follows the block, as after every other
statement that ends in a block (`if`, `while`, `defer`); a `;` there is the
usual `empty-statement` error. There is no lexing change. The statement
parser (`parse_let_else` in `src/statement_parser.cpp`) recognizes the form
by a top-level `else {` after `:=`, parses the part before `else` as the
declaration it spells, and parses the block as a nested body.

## Rules and diagnostics

- The initializer is one `value as T`: an `as` cast at its top level.
- The block does not complete normally: every path through it ends as a
  function body's do for the missing-return check (LANGUAGE.md, "Every
  path returns a value"), as `let-else-falls-through` below lists.
- `name` is in scope after the statement only: not in its initializer and
  not in the block. The `defer` and `try-operator` rules apply in the block
  as in any block, so a `return` from a let-else inside a `defer` is
  `defer-control-flow`, and `?` may be used where the function can return
  early, including in the initializer.
- The names are objects, as `:=` always declares, initialized as by the
  same declaration without `else`: `T` is copied from a value that is used
  later, also in the block, and moved from a temporary, a value's definite
  last use or `move value`. So `p := make() as std::unique_ptr<int> else {
  ... }` takes the pointer, a change of `value` leaves `name` as it is, and a
  change of `name` leaves `value`. Condition and `inspect` bindings, which
  name a part of their subject, copy nothing.
- The flow analyses see the block as a path that leaves the scope: a local
  initialized only in the block is uninitialized after the statement, a
  move in the block does not reach the code after it, and a definite last
  use in the block moves.

Diagnostics:

- `let-else-initializer`: the initializer is not `value as T`, or the
  declaration has a type, `n: int = o as int else { ... }`, where a
  let-else declares with `:=`.
- `let-else-falls-through`: the block may complete normally. Its paths
  end as a function body's do for a missing return: at `return`, `throw`,
  `break`, `continue`, a call of a function that does not return (a
  standard one such as `std::abort`, or one a Cpp1 line declares
  `[[noreturn]]`, but not a Cpp2 function of that name), or a `while true`
  loop that no `break` leaves.

## Limits

- The test is `is T`, so a value whose type converts to `T` without being
  one (an `int` cast `as long`) runs the block.
- Only `:=` declares; `name: T = value as T else { ... }` is not a let-else.
- A binding used in the block is `undeclared-name`, from the typed checks.

Tests: [`let_else.cpp2`](../../tests/ports/language/let_else.cpp2),
[`let_else_error.cpp2`](../../tests/ports/language/let_else_error.cpp2);
[`let_else_test.cpp`](../../tests/unit/let_else_test.cpp).
