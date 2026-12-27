# `use-after-move`

A check that is on by default; off with `-no-use-after-move`.
It is a typed check, so `-translate-only`, which does not ask Clang,
reports nothing.

## What it reports

A flow analysis of each function body follows each explicit `move x`
argument. After `f(move x)`, a mention of `x` before it has a new value is
an error, `use-after-move`, when every path to the mention moved it.

It is a warning when some run may not use a moved value:
`use-after-maybe-move` when only some paths to the mention moved it, and
`move-in-loop` when a name declared outside a loop is moved inside it, on a path
that reaches its use on the next iteration, or in the guard or value of a
for-comprehension. Each move is reported
once. The generated Cpp1 is the same with the check on or off.

To use a name again after moving it, assign it first, `x = ();`, or call a
member that gives it a new value, `x.clear()`. To keep its value, pass
`copy x` instead. For a consumed
[`@linear`](../experiments/linear.md) value, all of these are errors.

## Why it is useful

A `move x` is the programmer's claim that `x` is not needed afterwards, and
nothing else checks that claim. A later read sees a valid but unspecified value, often an empty string or
container, so the bug shows up as wrong output far from its cause.

The trade-off: the analysis is conservative about paths. A name moved on
one branch and read after the join is reported even when the program's
logic guarantees the branch is not taken; to silence it, assign the name
again or restructure the code.

## Prior art

- **Rust's borrow checker** rejects any use of a moved value (error E0382)
  unless it was assigned again, on every path, including moves in loops.
  This check is the same rule, with a warning for a use that only some paths
  or iterations make; `-Werror=use-after-maybe-move -Werror=move-in-loop` makes
  those errors too.
- **clang-tidy's `bugprone-use-after-move`** finds the same bug in Cpp1
  after `std::move` or `std::forward`. It treats assignment, `clear()` and
  similar calls, and `[[clang::reinitializes]]` members as
  reinitialization, and also any call given the name as a non-const
  reference or pointer. Here a call counts only when it is marked (Calls
  that give a name a new value).

## Example

`msg` is moved into the outbox, assigned again, and moved again:

```cpp
#include <iostream>
#include <string>
#include <vector>

send: (inout outbox: std::vector<std::string>, move msg: std::string) = {
    outbox.push_back(move msg);
}

main: () = {
    outbox: std::vector<std::string> = ();
    msg: std::string = "hello";
    send(outbox, move msg);
    msg = "world";
    send(outbox, move msg);
    std::cout << outbox[0] << " " << outbox[1] << "\n";
}
```

The Cpp1:

```cpp
    send(outbox, std::move(msg));
    msg = "world";
    send(outbox, std::move(msg));
```

Output:

```
hello world
```

Reported: a read after a move, and a read after a move on one branch.

```cpp
main: (args) -> int = {
    outbox: std::vector<std::string> = ();
    msg: std::string = "hello";
    send(outbox, move msg);
    std::cout << "sent " << msg << "\n";             // line 13
    note: std::string = "verbose";
    if args.ssize() > 1 {
        send(outbox, move note);
    }
    std::cout << note.size() << " " << outbox.size() << "\n";   // line 18
    return 0;
}
```

```
bad.cpp2(13,29): error: msg was moved on line 12 and is used here [use-after-move]
bad.cpp2(18,18): warning: note may have been moved on line 16 and is used here [use-after-maybe-move]
```

Without the check, the program would print the moved-from string, `sent `.

Reported: a move inside a loop that the next iteration reads. The second
loop assigns `reply` before each move, so it is not reported.

```cpp
main: () = {
    outbox: std::vector<std::string> = ();
    line: std::string = "header";
    for (1, 2, 3) do (i) {
        line += std::to_string(i);
        send(outbox, move line);                     // line 14
    }
    reply: std::string = "";
    for (1, 2, 3) do (i) {
        reply = "reply " + std::to_string(i);
        send(outbox, move reply);
    }
    std::cout << outbox.ssize() << "\n";
}
```

```
loop.cpp2(14,27): warning: line is moved inside a loop and is used moved-from on the next iteration [move-in-loop]
```

## Calls that give a name a new value

`x = value` and an `out x` argument give `x` a new value. So does a call
of a function marked as doing so whatever the value was before:

- `x.f()` where `f` is a member function marked `[[clang::reinitializes]]`,
  Clang's attribute;
- `f(x)` where the parameter is marked `[[cpp2::reinitializes]]`, in a
  header also compiled elsewhere `CPP2_REINITIALIZES` of `cpp2borrow.h`.

Both are read from a Cpp1 declaration or a
[borrow rules file](invalidated-view.md#borrow-rules-files), as
`lib::pool::drain clang::reinitializes` or
`lib::read(_, [[cpp2::reinitializes]] _)`. The default rules
(`runtime/borrow-rules.txt`) mark `clear`, `assign` and `assign_range` of
the containers and strings, `reset` and `emplace` of the smart pointers,
`std::optional`, `std::any` and `std::variant`, and the string that
`std::getline` or `>>` reads into. So this loop has no report:

```cpp
while std::getline(in, line) && !line.empty() {
    lines.push_back(move line);
}
```

A Cpp2 function says the same with an `out` parameter. An `inout`
parameter reads its argument, so passing a moved name to one is a use.

## Rules and diagnostics

- Followed: locals other than `static` ones, destructuring bindings, and parameters other than
  `in` (of functions, statements, range `for` loops and handlers), whose
  type Clang gives as not a scalar. Moving an `int` or a pointer leaves it unchanged, so those are
  not followed, and an `in` parameter is a const reference that a move
  copies, as is a capture `x$` in a function expression's body.
- The type is the one Clang gives the name, deduced types included, so
  `n := args.ssize()` is a scalar and `s := make_name()` is followed when
  `make_name` returns a string. A template is checked in each of its
  instantiations, with that instantiation's types, and a report names the
  instantiation, `(in \`f<std::string>\`)`; a template that is not
  instantiated is not checked.
- A translation with errors before Clang (the translator's own) runs no
  typed check, so it reports no move diagnostics.
- A mention of a name that refers into a local reads that local: a
  condition binding
  ([`condition-bindings`](condition-bindings.md)), a name that an `inspect`
  alternative binds or a local whose type is visibly a reference. So in `if v is T as n { take(move v); use(n); }`,
  the use of `n` is `use-after-move` of `v`.
- The later operands of a condition and its body run after the test and
  the operands before them, so in `if v is T as n && take(move v) { use(n); }`
  the use of `n` in the body is `use-after-move` of `v`.
- A name that a pattern binds is read-only, so it is not itself moved.
- A move is an explicit `move x` argument, or `move xs...`, which moves
  each element of the pack `xs`. `return x;`, which also moves, ends the
  function.
- `x = value`, an `out x` argument and a marked call (Calls that give a
  name a new value) make `x` usable again. In one statement, one that is
  evaluated before a mention or a move, as an earlier operand of `&&`,
  applies to it.
- `Base = move that;` in a constructor or assignment moves only the base, so
  the function may use the other members of `that` after it.
- `x == nullptr` and `x != nullptr` are no use of `x`: they ask whether a
  pointer was moved from, and a moved `std::unique_ptr` or
  `std::shared_ptr` is null.
- At a join of paths, a name moved on every incoming path is moved, and on
  some path maybe moved.
- `return`, `break`, `continue` and `throw` end a path, so a move followed
  by `return` does not affect code after the `if`. Returning, by `return`
  or the end of the body, reads the named return values and, after the
  defers, what the postconditions mention apart from their `$` captures, so
  `post(s.empty())` after `g(move s);` is `use-after-move` at `s` there.
- The alternatives of an `inspect` are separate paths, like the branches
  of an `if`, and so are the paths that stop before each operand of `&&` or
  `||` after the first: `b && take(move x)` maybe moves `x`.
- A `try` handler starts from the join of the state before the `try` and
  the state after each statement of the try block. After the `try`
  statement, the state is the join of the end of the try block and of each
  handler.
- Under [`try-operator`](../experiments/try-operator.md), the operands of a statement's
  `?`s are evaluated before the rest of it, in the order they are hoisted,
  and the function may return after each one: the defers run and the named
  return values are read on that path.
- A loop is analysed again from the join of the state entering it and the
  state at the end of its body. After the loop, a name moved inside it may
  have been moved.
- A [`defer`](../experiments/defer.md) body runs at the end of its block, so it sees the
  moves made after the `defer` statement.
- Each move is reported at most once, at the first mention after it. For
  a move in a loop that is the `move-in-loop` at the next iteration, so a
  later mention after the loop is not reported again.
- A name moved and mentioned again in the same statement, `take(move y, y)`,
  is `use-after-move`, unless C++ reads the other mention before the move:
  an earlier operand of `&&` or `||`, as in `y.empty() && take(move y)`, an
  `inspect` subject before the value of an alternative (`take(move v as T)`
  there moves `v`, and a use of the name bound to it after that is
  reported), and an earlier alternative's pattern or guard, or an
  alternative's pattern before its guard and value. The subject refers to the name, and
  is read again by the patterns tested after a move in a pattern or guard. The operands of other operators and the
  arguments of a call are unsequenced, and a mention in an earlier operand
  of `<<` or in a list may be bound to a reference that is read after the
  move, so those are reported.

Diagnostics:

- `use-after-move` (error): a mention after a move on every path, or in the same
  statement as the move.
- `use-after-maybe-move` (warning): a mention after a move on some path.
- `move-in-loop` (warning): a name declared outside a loop is moved inside it and
  used, without being assigned again, on the next iteration; or a name
  declared outside a for-comprehension (experiment
  [`comprehension`](../experiments/comprehension.md)) is moved in its guard or value,
  which are evaluated once per element.

[`linear`](../experiments/linear.md) uses the same analysis for `@linear`
values, also with `-no-use-after-move`, and reports them as errors.

Tests: [`use_after_move.cpp2`](../../tests/ports/safety/use_after_move.cpp2),
[`use_after_move_error.cpp2`](../../tests/ports/language/use_after_move_error.cpp2),
[`use_after_move_warning.cpp2`](../../tests/ports/safety/use_after_move_warning.cpp2),
[`use_after_move_condition_error.cpp2`](../../tests/ports/safety/use_after_move_condition_error.cpp2),
[`use_after_move_refill.cpp2`](../../tests/ports/safety/use_after_move_refill.cpp2),
[`use_after_move_test.cpp`](../../tests/unit/use_after_move_test.cpp).
