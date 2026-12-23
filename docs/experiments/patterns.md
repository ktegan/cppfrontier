# `patterns`

Enable with `-experiment=patterns`.
Explores: a new feature.

## What it enables

An `is` alternative of `inspect` can do more than test a type or a value:

- destructure: `is T(a, _)` binds the elements of `subject as T`, and
  `is (a, b)` binds the elements of the subject itself;
- list alternatives: `is A | B` matches either, where each part is a type
  or a value;
- bind: `is T as c` names `subject as T`;
- guard: `is T(r) if r > 1.0` matches only when the condition holds, and
  otherwise falls through to the next alternative.

With the experiment, `is _` is not always required. An `inspect` whose subject is an
[`@adt`](adt.md) or `@enum` value (or, with [`sealed`](sealed.md), a sealed
hierarchy) may instead list every case, and Clang's check of the
translation reports a missing one.

## Why it is useful

Default Cpp2 `inspect` can only say which type or value matched. Using the
matched value means writing `v as T` again in the result expression, and
anything conditional on it needs a nested `inspect` or an `if` outside.
Pairs and tuples cannot be taken apart at all. Guards, bindings and
destructuring cover these cases in the alternative itself.

Exhaustiveness turns a missing case into a translation error instead of a
wildcard that silently returns a default. Without `is _`, an `inspect`
that does not match at run time calls `std::terminate()`; the coverage check
makes that unreachable for sum types.

## Prior art

- **P2392** (Herb Sutter), "Pattern matching using `is` and `as`", is the
  basis of Cpp2's `inspect`. **P2688** (Michael Park), "Pattern Matching:
  `match` Expression", proposes guards, bindings and structured-binding
  patterns for C++. This experiment adds similar forms within the existing
  `is`/`as` syntax.
- **Rust's `match`** has or-patterns `A | B`, tuple patterns `(a, _)`,
  bindings `name @ pattern` and `if` guards, and rejects a `match` on an
  enum that misses a variant. The experiment's check is the same but only
  for `@adt`, `@enum` and sealed types; other subjects still need `is _`.
- **OCaml's `match`** spells the binding the same way, `pattern as name`,
  and uses `when` for guards. OCaml reports a non-exhaustive match as a
  warning; here it is an error.

## Example

```cpp
#include <iostream>
#include <string>
#include <utility>
#include <variant>

Light: @enum type = { red; amber; green; }

next: (l: Light) -> Light = inspect l -> Light {
    is (Light::red) = Light::green;
    is (Light::green) = Light::amber;
    is (Light::amber) = Light::red;
};

Value: type == std::variant<int, double, std::string>;

describe: (v: Value) -> std::string = inspect v -> std::string {
    is int as n if n < 0 = "negative";
    is int | double = "number";
    is std::string as s if s.empty() = "empty text";
    is _ = "text";
};

where: (p: std::pair<int, int>) -> std::string = inspect p -> std::string {
    is (x, y) if x == y = "on the diagonal";
    is (x, _) if x == 0 = "on the y axis";
    is (_, y) = "off the diagonal, y = " + std::to_string(y);
};

main: () = {
    std::cout << next(Light::red).to_string() << "\n";
    std::cout << describe(-3) << ", " << describe(2.5) << ", " << describe(std::string()) << "\n";
    std::cout << where(std::pair(2, 2)) << "; " << where(std::pair(0, 5)) << "; " << where(std::pair(1, 7)) << "\n";
}
```

Each alternative becomes its own `if` inside the inspect's lambda, so a
failed guard falls through. An alternative whose patterns cannot match a
subject of its type (each `is` test is statically `std::false_type`) is left
out, with its bindings, guard and value, inside an `if constexpr`; an
alternative whose patterns can match has its guard and value checked, and a
value that does not initialize the result type is an error (LANGUAGE.md,
"`inspect` result type"). Bindings are references to `__cpp2_expr as T`
(`cpp2::impl::bound_value<T>`, which is the subject itself for a template
`T` and `nonesuch` for a subject that is not a specialization of it), or to
the subject itself for a concept or a list `A | B`, or to the elements of a
structured binding. Bindings of `T` are made only where that yields a
value, and bindings of the subject only where a test may succeed, so in a
template whose subject does not convert to `T`, or fails every test of the
types and concepts statically, the alternative, whose test fails, is left
out. A tuple pattern is made only where the subject's type is tuple-like
(`std::tuple_size<T>` is complete), an array or an aggregate with as many
elements as the pattern has names (`cpp2::impl::destructurable`, in
`runtime/cpp2util.h`), so in a template it is left out for any other
subject:

```cpp
    if constexpr( !std::is_same_v<decltype(cpp2::impl::is<int>(__cpp2_expr)), std::false_type> ) { if (cpp2::impl::is<int>(__cpp2_expr)) { if constexpr( requires{cpp2::impl::bound_value<int>(__cpp2_expr);} ) if constexpr( !std::is_same_v<CPP2_TYPEOF((cpp2::impl::bound_value<int>(__cpp2_expr))), cpp2::nonesuch_> ) { [[maybe_unused]] auto&& n = cpp2::impl::bound_value<int>(__cpp2_expr); if (cpp2::impl::cmp_less_literal(n,cpp2::impl::zero)) { // ...
    if constexpr( !std::is_same_v<decltype(cpp2::impl::is<int>(__cpp2_expr)), std::false_type> || !std::is_same_v<decltype(cpp2::impl::is<double>(__cpp2_expr)), std::false_type> ) { if (cpp2::impl::is<int>(__cpp2_expr) || cpp2::impl::is<double>(__cpp2_expr)) { // ...
    // ...
    { if constexpr( cpp2::impl::destructurable<CPP2_TYPEOF(__cpp2_expr), 2> ) { [[maybe_unused]] auto&& [x, y] = __cpp2_expr; if (x == y) { // ...
```

`next` has no `is _`, so its chain ends in `std::terminate()`, which the
coverage check makes unreachable. So does `where`'s, since its last tuple
pattern is left out for a subject it cannot take apart; a `static_assert`
before it requires that one of its unguarded tuple patterns takes the
subject apart, so in a template a subject that none takes apart is a
compile error, not a run-time `std::terminate()`:

```cpp
    if constexpr( !std::is_same_v<decltype(cpp2::impl::is(__cpp2_expr, (Light::amber))), std::false_type> ) { if (cpp2::impl::is(__cpp2_expr, (Light::amber))) { static_assert(requires { Light{Light::red}; }, "inspect alternative value does not initialize the result type"); return Light{Light::red}; } } std::terminate();
```

Output:

```
green
negative, number, empty text
on the diagonal; on the y axis; off the diagonal, y = 7
```

Rejected: `next` without the `amber` alternative.

```
r.cpp2:3:29: error: inspect of 'Light' does not cover Light::amber - add alternatives or 'is _' [inspect-not-exhaustive]
```

Without the experiment, the same `next` and any of the new forms are errors:

```
r.cpp2:3:29: error: an inspect expression must have an `is _` match-anything wildcard alternative [invalid-inspect]
d.cpp2:15:50: error: destructuring, alternatives, bindings and guards in an inspect alternative require '-experiment=patterns' [invalid-inspect]
```

## Grammar

```
alternative:
    alt-name? is-type-constraint '=' statement
    alt-name? is-value-constraint '=' statement
    alt-name? as-type-cast '=' statement
    'is' pattern pattern-types? pattern-binding? pattern-guard? '=' statement   // added

pattern:
    type-id tuple-pattern?
    tuple-pattern
    expression

tuple-pattern:
    '(' pattern-name ',' pattern-name-seq ')'

pattern-name-seq:
    pattern-name
    pattern-name-seq ',' pattern-name

pattern-name:
    identifier
    '_'

pattern-types:
    '|' pattern-alt
    pattern-types '|' pattern-alt

pattern-alt:
    type-id
    expression

pattern-binding:
    'as' identifier

pattern-guard:
    'if' logical-or-expression
```

The productions extend `alternative` in `inspect-expression`; the parser
is `alternative` in `src/expression_parser.cpp`, which reads the extra
parts after the pattern in this fixed order. As in the default language, a pattern that
starts with `(`, a sign or a literal is a value; otherwise it is a type-id.
Each `pattern-alt` after `|` is read by the same rule. A parenthesized list of two or more plain names is a `tuple-pattern`
rather than a value; any other list, as `(1, b)`, is `comma-operator`, as
elsewhere. The value is still `'=' expression ';'`.

There is no lexing change: `|` and `if` are existing tokens, and `as` is
read as the binding only after a pattern.

## Rules and diagnostics

- Alternatives are tried in order. An alternative's bindings are visible
  only in its guard and value, and there they hide outer names of the same
  spelling.
- `is T(a, b)` binds a structured binding of `subject as T`; `is (a, b)`
  binds one of the subject. `_` skips an element. A template or a concept
  `T` tests the subject's own type, so `is std::vector as v` and
  `is C as c` bind the subject itself. In a template, an alternative whose
  subject does not convert to `T`, whose subject binding fails every test
  of its types and concepts statically, or, for `is (a, b)`,
  whose subject is not a tuple-like type, an array or an aggregate with
  one element per name, is left out. Outside a template such a tuple
  pattern, or a destructuring `is T(a, b)` of a `T` that is none of these,
  is `invalid-inspect` (reported by Clang, which checks the structured
  binding even where it is left out).
- `use-after-move` and `linear` do not follow a move out of an
  alternative's binding, whose scope is one guard and value.
- `is A | B` matches if either test does. Each part is a type or a value,
  read by the same rule as the first pattern, so `is (1) | (2) | 3` lists
  values. With `as c` it binds the subject itself, since there is no single
  type to convert to. A destructuring is not combined with `|`, before or
  after it (`is A | B(b)`), and `_`
  takes neither `|` nor a destructuring. A parenthesized list after `is`,
  `(a, 1)`, is a tuple pattern, and a destructuring lists only names and
  `_`, so `is (a, 1)` and `is T(a, (b, c))` are both `invalid-inspect`.
- An `inspect` of a type, `inspect T`, has no value to bind: a binding or
  a destructuring there is `type-subject-value`, as a value after `is` or
  `|` is.
- A guard that is false moves on to the next alternative. A guard may be
  parenthesized, `if (n < 0)`. A guard is evaluated only when its pattern
  matches, so a move or consumption in it happens on some paths only, and
  an `out` argument in an alternative's value is exclusive with one in a
  later alternative's guard, which is never evaluated after it. The value
  is evaluated only when the guard is true, so `out` arguments in a guard
  initialize their object for the value as an `if` condition's do for its
  branch, where they are evaluated on every path through the guard or
  whenever it is true: `is int as i if i > 0 && parse(i, out n) = n`. An alternative after an unguarded `is _`,
  with or without `as c`, is `unreachable-alternative`, as without the
  experiment; one after `is _ if c` or a tuple pattern is not. So is one
  whose pattern before `as` is spelled as an earlier unguarded
  alternative's, whatever its name and guard: `is int as j if j > 0` after
  `is int as i`.
- Coverage: only an unguarded `_` or tuple pattern, with or without
  `as c`, matches anything; `is _ if c` and `is (a, b) if c` do not. An
  inspect without an unguarded `_` whose subject none of its unguarded tuple
  patterns takes apart, as in a template instantiated for an `int`, is a
  compile error, a `static_assert` that "no tuple pattern of this inspect
  takes the subject apart". The
  base check still requires such an alternative in every inspect.
  `check_inspect_patterns` (`src/inspect_patterns.cpp`) defers that error
  to a typed check after Clang, `check_inspect_exhaustiveness`, which
  decides it in each instantiation from Clang's facts: the subject's type,
  whatever expression the subject is (a name, `this`, a member, `p*` of a
  pointer or smart pointer, a capture `x$`, a call), with `const`,
  references and aliases looked through, must be an `@adt` or `@enum` type,
  or a `@sealed` base type with that experiment, and the unguarded
  alternatives must name every case: a type case as a type, `is Event::Key`
  or `is const Event::Key`, an enumerator as a value, `is (Light::red)`,
  or the type itself, as `is Payment`. A case is a member of the subject's
  own type, so in `f<int>` `is Opt<int>::none` names a case of the subject
  `Opt<int>`, while for an `Opt<double>` it covers nothing. A template
  that is never instantiated is not checked; elsewhere, a subject whose
  type Clang's facts do not give needs `is _`. With `-translate-only`,
  which has no facts, an inspect without `is _` is not checked, and one
  that matches no alternative calls `std::terminate()`. `is Light::red` reads the
  enumerator as a type-id, which is `value-after-is`. A guarded alternative does not count toward coverage. A
  `@flag_enum` has no recorded cases, since its values combine, so an
  inspect of one needs `is _`.
- Without the experiment the new forms are `invalid-inspect`.

Diagnostics:

- `inspect-not-exhaustive`: an inspect of a sum type misses cases; the
  message lists them.
- `invalid-inspect`: no unguarded `is _` or tuple pattern, and the subject
  is not an `@adt`, `@enum` or `@sealed` sum type; a tuple pattern or
  destructuring outside a template whose value is not a tuple-like type, an
  array or an aggregate with one element per name; or, without the
  experiment, an alternative uses one of the new forms.

Full entry: [`docs/EXPERIMENTS.md`](../EXPERIMENTS.md#current-experiments).

Tests: [`patterns.cpp2`](../../tests/ports/experiments/patterns.cpp2),
[`patterns_error.cpp2`](../../tests/ports/experiments/patterns_error.cpp2),
[`patterns_coverage_error.cpp2`](../../tests/ports/experiments/patterns_coverage_error.cpp2),
[`patterns_expressions.cpp2`](../../tests/ports/experiments/patterns_expressions.cpp2),
[`patterns_guards.cpp2`](../../tests/ports/experiments/patterns_guards.cpp2),
[`patterns_nonlocal.cpp2`](../../tests/ports/experiments/patterns_nonlocal.cpp2),
[`patterns_subjects.cpp2`](../../tests/ports/experiments/patterns_subjects.cpp2),
[`patterns_templates.cpp2`](../../tests/ports/experiments/patterns_templates.cpp2),
and through `sealed`, [`sealed.cpp2`](../../tests/ports/experiments/sealed.cpp2)
and [`sealed_error.cpp2`](../../tests/ports/experiments/sealed_error.cpp2);
[`experiment_patterns_test.cpp`](../../tests/unit/experiment_patterns_test.cpp).
