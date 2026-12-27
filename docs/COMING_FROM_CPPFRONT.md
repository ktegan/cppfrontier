# Coming from cppfront

cppfrontier compiles the Cpp2 that
[cppfront's documentation](https://hsutter.github.io/cppfront/) describes, and
takes cppfront's flags. In some places it asks you to spell out what cppfront
does silently, so existing code can need small edits. Of the 116 `pure2`
regression tests of cppfront that are valid programs, 101 compile here unedited
with `-include-std`, and 6 more with `-no-use-after-move`, since they print
moved-from objects on purpose.

## Moving a program over

1. Compile a file with `cppfrontier -Werror=copied-last-use app.cpp2`. Each error
   names the line and says what to write; the tables below are the full list.
2. Make the edits and compile again, since some checks run only once the others pass.
3. Run the program's own tests. `-upstream-warnings` points at what compiles in
   both and means something else here: `x is 1 && y is 2`, which cppfront reads as
   `x is (1 && y is 2)`; `for (v) do (x)`, which cppfront runs once, for `v` itself;
   and `for v next i++ do (copy i)`, where cppfront's `i++` is the loop's `i`.

The edits are mechanical, and a coding assistant that is given this page and the
error output can make them.

## What you may have to change

| cppfront accepts | Here, write | Because |
|---|---|---|
| `f(x)`, the last use of `x`, to move `x` | `f(move x)` | Adding a line below does not change what a line above does. Without `move`, `f(x)` copies, with the warning `copied-last-use` where a move would be cheaper, and is an error for a `move` parameter |
| `x.f()` when `x` has a member `f` that cannot be called, to call a function `f(x)` | `f(x)` | A private or mistyped member call does not turn into another call |
| `a := n++;` | `n++; a := n;` for the new value, `a := n; n++;` for the old | cppfront's `n++` gives the *new* value, C++'s the old one. `n++` is a statement here |
| `:() = { n$++; }` | `:() = { n&$*++; }`, or take an `inout` parameter | `n$` is a read-only copy; cppfront changes a hidden copy, not `n` |
| `:() = limit` for a member `limit` | `this.limit`, or `limit$` for a copy | It shows that the function expression refers to the object, which must then outlive it |
| `v: std::vector<int> = (5);` | `= (5,)` for one element, `= std::vector<int>(5)` for five zeros | `=` calls no `explicit` constructor, as in C++; name the type to call one |
| `for (x) do (y)`, to run once for `x` | `for (x,) do (y)` | `(x)` is only `x` in parentheses, a range to iterate |
| `f(a = b)`, `return a = b;` | `a = b;` first, then use `a` | An assignment is a statement |
| `010` | `0o10`, or `10` | A leading zero means octal in C++ |
| `args.argv[0]` | `args[0]` | A subscript of a raw pointer is not checked |

## New errors for code that compiled

These report bugs rather than style:

- a pointer, view, iterator or function expression used after the object it
  refers into has changed or gone away
  ([dangling references](highlights/memory-safety.md));
- a function that can reach its end without returning a value;
- a variable read after `move x`, before it is assigned again
  ([moves](LANGUAGE.md#moves));
- a pointer compared with a string literal, which compares addresses.

## What is different when you run it

- **Clang is built in.** `cppfrontier app.cpp2` also compiles what it generated, and
  reports C++ errors at your Cpp2 lines. `-exe app` links a program.
- **`-translate-only`** does what cppfront does: it writes the `.cpp` for another
  compiler and skips Clang, and with it the checks that need exact types.
- **`inspect` may leave out `is _`** when it names every case, and is then an error
  when a new case is added.

## Everything else

- [UPSTREAM_DIFFERENCES.md](UPSTREAM_DIFFERENCES.md): every known difference, for
  looking up one construct.
- [LANGUAGE.md](LANGUAGE.md): the rules where cppfront's documentation leaves a
  question open.
- [DIAGNOSTICS.md](DIAGNOSTICS.md): each error code, with the rule behind it.
