# `owning-last-use`

Enable with `-experiment=owning-last-use`.
Explores: [`LANGUAGE.md` "Moves and last use"](../LANGUAGE.md#moves-and-last-use),
which says when a local refers to the objects it is made from.

## What it enables

Cpp2 moves from a local or a `copy`/`move` parameter at its definite last
use. A later mention of a local that may refer to it, made from it,
assigned from it or passed beside it to a call that may change it, keeps
`s` unmoved unless the local's type owns its data. Where the translator
does not know the type, the last use is
`cpp2::impl::last_use<decltype(h)>(s)`, and the runtime's
`cpp2::impl::owner` decides when the Cpp1 compiles
([`LANGUAGE.md` "Moves and last use"](../LANGUAGE.md#moves-and-last-use)).
By default a class that `owner` does not know, as a Cpp1 class with no
`cpp2::owns_data` specialization, owns its data.

The experiment inverts that default: each holder is
`cpp2::impl::known_owner<decltype(h)>`, so a class neither listed by the
translator (`__cpp2_data`) nor specialized may refer, and `s` stays
unmoved.

## Why it is useful

A Cpp1 class with a pointer or view member that its author did not
specialize moves `s` from under it by default. With Clang, the default
translation, that last use is the error `unknown-holder-last-use`, so the
author copies at that use or specializes `cpp2::owns_data`; with
`-translate-only` it moves silently. The experiment needs no
specialization: an unknown type counts as possibly holding, so the last use
copies, with `-translate-only` too, and no error is reported.

The cost is fewer implicit moves where a Cpp1 class owns its data but is
not specialized. A move-only object stays unmoved too, which
is `move-only-held` as a `copy` parameter's argument and
`move-argument-held`, as for any other value, as a `move` parameter's,
until the argument is written `move x`.

## Prior art

- **Rust** knows from each type whether a value borrows: a type with a
  lifetime parameter, as `&str` or `Iter<'a, T>`, holds a borrow, and the
  borrow checker keeps the source alive while it is used. An owned type such
  as `String` has none. The experiment approximates "has no lifetime
  parameter" with "known to own its data".
- **C++ `[[clang::lifetimebound]]`** and P1179 (the lifetime profile) mark
  or infer the parameters a result may refer to. The default rules work the
  same way, form by form. The experiment takes the conservative side where
  nothing is known.
- **Swift** copies and destroys values by reference counting and has no
  implicit move at a last use to make unsafe.

## Example

```cpp
struct box { std::string text; };

take: (copy s: std::string) = std::cout << s.size() << "\n";

main: () = {
    s: std::string = "a string long enough to live on the heap";
    b: box = (s);
    take(s);
    std::cout << b.text << "\n";
}
```

Both with and without the flag, `b` may refer to `s`:

```cpp
    take(cpp2::impl::last_use_forward<decltype(s), decltype(b)>(s));
```

By default `owner<box>` holds, so `s` moves, and no error is reported,
since a `box` owns its `std::string`; a `box` holding a `const char*` would
be `unknown-holder-last-use`. With the flag the holder is
`cpp2::impl::known_owner<decltype(b)>`, which does not hold for `box`, an
unknown Cpp1 class, so `take(s)` copies.

## Rules and diagnostics

The rules are those of
[`LANGUAGE.md` "Moves and last use"](../LANGUAGE.md#moves-and-last-use),
with `cpp2::impl::owner` deciding a class it does not know not to own its
data. The experiment adds no diagnostics, and `unknown-holder-last-use`
is never reported under it, since `known_owner` makes `owner` false for
every class it does not know. Keeping `s` instead of moving it can change
which overload a call takes.

Full entry: [`EXPERIMENTS.md`](../EXPERIMENTS.md#current-experiments).

Tests:
[`owning_last_use.cpp2`](../../tests/ports/experiments/owning_last_use.cpp2),
[`owning_last_use_default.cpp2`](../../tests/ports/experiments/owning_last_use_default.cpp2),
[`owning_last_use_unknown_holder.cpp2`](../../tests/ports/experiments/owning_last_use_unknown_holder.cpp2),
[`experiments_test.cpp`](../../tests/unit/experiments_test.cpp).
