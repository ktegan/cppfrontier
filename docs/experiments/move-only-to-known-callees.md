# `move-only-to-known-callees`

Enable with `-experiment=move-only-to-known-callees`.
Explores: [`LANGUAGE.md` "Moves and last use"](../LANGUAGE.md#moves-and-last-use),
the alternative to moving into a callee whose parameter is not known.

## What it enables

Cpp2 moves from a local or a `copy`/`move` parameter at its definite last
use. By default the translator moves every such use, including a whole call
argument, unless the parameter is known to be a non-const lvalue reference:
one of a function that Cpp1 lines declare, or of a listed standard function,
as `std::exchange(x, 0)`
([LANGUAGE.md](../LANGUAGE.md#moves-and-last-use) "Reference parameters").
Otherwise it moves without knowing what the callee does with the argument.
When the callee takes a non-const lvalue reference, as a function of a Cpp1
header or a Cpp2 `inout` parameter does, the moved argument cannot bind and
the Cpp1 does not compile, or, for a function of this file whose every candidate takes it
in an `inout` parameter other than a virtual function's `this`, and whose
name no Cpp1 line holds, the translator reports `inout-last-use`. The workaround is a later
mention, `_ = x;`.

With the experiment, a last use that is a whole call argument, `f(x)`, is
moved only when the callee takes it by value or rvalue reference. With
Clang's check of the translation, Clang decides this for every callee, Cpp1
functions and constructors included (see the rules below). With
`-translate-only` and in the language server, which have no Clang
translation to ask, the translator decides from what it knows: `f` names
functions of this program, or an object of a deduced
type that a function expression initializes, `f := :(move s: std::string) = ...`,
or is a function expression called where it appears, or `f` is a type of
this program, as `T(x)` or `new<T>(x)`, whose constructors are its overloads,
and every overload viable for the argument count has a `copy`, `move` or
`forward` parameter in that position. Under UFCS the object of `x.f()` is the first argument: it is
moved when `f` is a member function of `x`'s type that takes `move this`,
or a function whose first parameter is `copy`, `move` or `forward`, and so
is the implicit `this` of an unqualified member call `f()` in a `move this`
function. Any other call argument is a use that is not moved. `move x` still asks for a
move. A last use that is
not a call argument, such as `x + y`, `y := x;`, `:T = x` or `return x;`,
still moves.

## Why it is useful

The default rule rejects code that is correct: passing a local stream to a
function with an `inout` parameter, as the last thing done with the stream,
is `inout-last-use` for a function of this program and an error in the
generated Cpp1 for a library function the translator does not see. The experiment moves only where moving is
what the callee wants, so it never passes an rvalue to a
parameter that cannot take one, and it never picks an rvalue overload
that the programmer did not ask for.

The cost is fewer implicit moves. `v.push_back(x)`, whose lvalue overload
takes `const T&`, copies its last-use argument unless the code says `move
x`, and so do calls the translator does not know under `-translate-only`.
The copy is never wrong, but it may be slower, and with a move-only type it
does not compile until `move` is added.

## Prior art

- **Rust** decides from the callee's signature: passing a non-`Copy`
  value to a by-value parameter moves it, and `&mut x` borrows it. Rust
  always knows the signature; the experiment knows it from Clang, and
  under `-translate-only` only for Cpp2 functions of the same program.
- **C++'s implicit move** (P1825, P2266) applies only to `return` and
  `throw` operands. The language never moves a call argument implicitly,
  because the callee might not expect it.
- **Swift's `consuming` and `borrowing` parameter modifiers** (SE-0377)
  state in the callee's signature whether a call takes ownership. That is
  the information the experiment reads from Cpp2's `copy`, `move` and
  `forward` passing styles.

## Example

```cpp
#include <fstream>

Message: type = {
    operator=: (out this) = { }
    operator=: (out this, that) = { std::cout << "copy "; }
    operator=: (out this, move that) = { std::cout << "move "; }
}

archive: (copy m: Message) = { }
send: (copy m: Message) = archive(m);
store: (copy m: Message, inout box: std::vector<Message>) = box.push_back(m);

write_report: (inout out: std::ostream, count: std::size_t) = {
    out << "messages: " << count << "\n";
}

main: () = {
    m: Message = ();
    box: std::vector<Message> = ();
    box.reserve(1);
    send(m);
    std::cout << "| ";
    store(m, box);
    std::cout << "\n";
    file: std::ofstream = ("report.txt");
    write_report(file, box.size());
}
```

Without the flag, every last use moves, so `file` would be moved into the
`inout` parameter of `write_report`, which the translator rejects:

```
mk.cpp2:26:18: error: 'file' is passed 'inout' at its last use, so the value the call leaves in it is never used - to discard it, add '_ = file;' after the call [inout-last-use]
```

With the flag, `archive` takes `m` by `copy`, so `send` still moves.
`push_back` of an lvalue takes `const Message&`, so `store` copies. `file` and `box` are
passed as lvalues:

```cpp
auto send(Message m) -> decltype(auto) { return archive(cpp2::move(m)); }
auto store(Message m, std::vector<Message>& box) -> decltype(auto) { return CPP2_UFCS(push_back)(box)(m); }
// ...
    write_report(file, CPP2_UFCS(size)(box)());
```
```
copy move | move copy
```

`report.txt` contains `messages: 1`. Writing `box.push_back(move m)` moves
in `store` again.

## Rules and diagnostics

- With Clang's check, an argument for an `inout` parameter of a function
  of this program is not moved, as without it, and the decision round
  decides each other whole call argument
  `f(..., x, ...)` that is a definite last use. A translation with such an
  argument is parsed twice: the second parse has the arguments decided. Each parse of the
  translation builds the call again with its last-use arguments not moved,
  in the context of the function, overload resolution, templates and
  argument-dependent lookup included, and the next round keeps the
  argument moved only when that call binds it to a parameter taken by
  value or by rvalue reference (a Cpp2 `copy`, `move` or `forward`
  parameter, a Cpp1 `T` or `T&&`), or to the object of a `move this`
  member function, or when the call is ill-formed with it not moved. The
  object of a UFCS call `x.f()` and of a member call is argument 0, and an
  explicit construction `T(x)` or `new<T>(x)` is a call of the
  constructor; a list initialization `:T = x`, an initializer, an operand
  and an interpolation `(x)$` are not calls, though the Cpp1 calls a
  function there. Each instantiation of a template is asked, and the argument is not
  moved when any of them binds it otherwise.
- With `-translate-only` and in the language server, a definite last use
  that is a whole argument of a call `f(..., x, ...)` is
  moved only when `f` finds functions of this program and every overload
  whose parameter count fits the call takes that position by `copy`,
  `move` or `forward`, with at least one such overload. When ordinary
  lookup finds only namespace functions, or none, argument-dependent lookup
  adds those named `f` of the namespaces of the argument types, as for
  `inout-last-use` ([LANGUAGE.md](../LANGUAGE.md#moves-and-last-use)). Default arguments
  and a trailing pack count when the overloads are matched. A whole
  argument `xs...` passes any number of arguments, so it is moved only when
  every such overload takes that position in a `copy`, `move` or `forward`
  parameter pack.
- There, the object `x` of a UFCS call `x.f()` or `x.f<T>()` is argument 0. It binds `this` of
  a member function `f` of the type of `x` when that type is known and has
  one, else the first parameter of the functions `f` that unqualified
  lookup finds, so a `move this` member function such as
  `release: (move this)` moves it.
- There, otherwise the mention is a use that is not moved: a Cpp1 callee, a
  function whose name a Cpp1 line or directive holds, which may declare
  another overload, a member function name, an `in`, `inout` or `out`
  parameter (or `this`), or overloads that disagree. So of the overloads
  `f: (in x: std::string)` and `f: (inout x: std::string)`, a last use
  `f(s)` calls the `inout` one, where by default the moved `s` calls the
  `in` one. For a type that `in` passes by value, as `int`, the overloads
  `f: (x: int)` and `f: (inout x: int)` make `f(i)` ambiguous in the Cpp1,
  as for any lvalue argument.
- `move x` moves explicitly. A last use outside a call argument moves as by
  default.
- The experiment adds no diagnostics. A whole call argument passed `inout`
  is not moved, so it is not `inout-last-use`: `swap_ends(a, b)` for
  `swap_ends: (inout x: int, inout y: int)` at the last use of `a` and `b`
  is accepted. A last use in another position still moves, so `w + 1` for
  a member `operator+: (inout this, k: int)` is `inout-last-use`.

Full entry: [`EXPERIMENTS.md`](../EXPERIMENTS.md#current-experiments).

Tests:
[`decision_round_test.cpp`](../../tests/unit/decision_round_test.cpp),
[`move_only_to_known_callees.cpp2`](../../tests/ports/experiments/move_only_to_known_callees.cpp2),
[`move_only_to_known_callees_default.cpp2`](../../tests/ports/experiments/move_only_to_known_callees_default.cpp2),
[`experiments_test.cpp`](../../tests/unit/experiments_test.cpp).
