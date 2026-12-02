# Cpp2 runtime

The headers that generated Cpp1 includes. `cpp2util.h` and its companions
`cpp2regex.h`, `cpp2taylor.h` and `cpp2ad_stack.h` are copied from
upstream cppfront `include/` (checkout 66eb614) so that language experiments can
change the runtime too; the others are this project's own. `cpp2try.h` holds
the `try-operator` experiment's `cpp2::try_hold` and `cpp2::try_failure`
(docs/EXPERIMENTS.md), included when lowering hoists a `?` operand.

Differences from upstream in `cpp2util.h`. The first forty-one are collected in
`upstream.patch` for submission upstream, the rest in `experiments.patch`;
`tools/runtime-patches.sh` checks that the patches reproduce the headers:

- `CPP2_ASSERT_IN_BOUNDS_IMPL` builds its message only when the check fails, so
  a bounds-checked subscript can be evaluated in a constant expression.
- `CPP2_ASSERT_IN_BOUNDS_IMPL` does not check a container with a `key_type`,
  such as `std::flat_map`, whose random-access iterators upstream's check
  takes for a sequence's, so `m[5] = 1` on an empty map reports a bounds
  violation.
- `unchecked_cast<T>(x)` falls back to `reinterpret_cast` when `static_cast`
  does not apply (between unrelated pointer types, or a pointer and an
  integer), so it is the one spelling for every type-unsafe cast
  (expressions.md "Casts").
- `deferred_init` and `out` have `construct_from(make)`, which constructs the
  object from the prvalue `make()` returns, so a list `x = (1, 2)` assigned
  to a deferred local or an uninitialized `out` parameter needs no copy or
  move of the object and still does not narrow.
- `finally_presuccess` stores its checks without `std::function` and is
  constexpr, and `contract_violation_in_constant_evaluation()`, which is not,
  is what a failed check calls in a constant evaluation, so a `==` function's
  contracts are checked when it is evaluated at compile time.
- `deferred_init` holds its object in a union member rather than a byte
  array, and constructs it with `std::construct_at` in a constant evaluation,
  which cannot use placement new; `out` reads `std::uncaught_exceptions()`
  only at run time. So a named return value, a local initialized later and
  an `out` argument work in a `==` function evaluated at compile time.
- `as` for `std::variant`, `std::any` and `std::optional` does not apply when
  the target is the operand's own type, so `v as V` is the general `as`,
  which returns `v`; upstream finds both overloads and the call is ambiguous.
  Nor does the general `as` construct `C{x}` from a `std::any` that can hold
  a `C`, so `a as std::vector<std::any>` is the vector `a` holds; upstream's
  call is ambiguous. `as` a type that a `std::optional` cannot hold, as
  `o as bool` or `o as std::any`, is a static assertion that suggests
  `o.has_value()` or `(o as V) as T`, and `o is bool` is `std::false_type`,
  so an `inspect` leaves out such an alternative; so is `as` a type that is
  no alternative of a `std::variant`, as `v as bool` or `v as std::any`,
  which suggests `(v as A) as T`, and `v is T` for such a `T` is
  `std::false_type`. Upstream's call is ambiguous where `C{x}` constructs
  and throws otherwise.
  A `std::optional` holds its value type and its bases, so `o as D` for a
  class `D` derived from the value type is such a static assertion; upstream's
  `static_cast`s the value to a `D`, which it never is. Nor does `is` for `std::any` and `std::optional` (nor, for
  `std::optional`, `is` a base of it), so `o is O` is the general `is`, statically true as for `std::variant` and every other type,
  also for an empty optional; upstream's is false. `o is T` for a
  `std::optional` that holds a value is whether `o as T` returns it: the
  value type or a base of it, or for an optional of a `*D`, a `*B` to a base
  `B` of `D`, which `o as *B` converts the value to. Upstream's compares the
  pointees of `T` and of the value type, so an optional of a `D` is a `*B`
  too, and its `o as *B` throws. `as`
  a cv-qualified type, `x as const int`, finds the `int` that such an `x`
  holds, as `x as int` does, and `x is const int` is true where it does;
  upstream's `a as const int` does not compile for a `std::any` that is not
  const, its `v as const int` always throws, and its `v is const int` is
  false.
  A value query `x is (v)` of a `std::optional` or `std::expected` is
  `x == v`, as for other types, so `o is (std::nullopt)` is true for an empty
  optional and `e is (std::unexpected(2))` for an expected holding the error
  `2`; upstream's compares only a held value and is false for both. One of a
  `std::variant` against a value of the variant's own type is `x == v` too,
  where upstream's compares the held alternative with the variant and is
  always false.
- `as` a base or a derived class of an rvalue operand is an rvalue
  reference, so `d as B` compiles at the last use of `d`, which moves it;
  upstream's `static_cast`s the rvalue to an lvalue reference, which does
  not compile.
- `cmp_less` and its siblings take `zero`, which lowering emits for a literal
  `0` operand: a comparison category, such as the result of `<=>`, is
  compared with the literal `0`, and any other operand with `0` as usual, so
  `(a <=> b) < 0` compiles; upstream passes the `0` as an `int`, which a
  comparison category does not compare with. `experiments.patch` adds the
  same overloads for `cmp_less_literal` and its siblings.
- An integer or character literal `as` a type other than an arithmetic type
  or `std::string` converts as an object of its type does, so `5 as S`
  constructs `S` as `x as S` does for an `int x`; upstream has no such
  overload, so the cast does not compile.
- `as_<C>(x)` reports "No safe 'as' cast available" when no `as` overload
  takes `x`, as for a class without a conversion to `C`, where upstream's
  first error is the failed call inside `as_`.
- `as_<C>(x)` passes its caller's location to an `as` that checks at run
  time, so a lossy `x as u32` reports the line of the cast; upstream's
  names the line inside `as_`.
- `Throw` takes the location to report, and `as` for `std::variant`,
  `std::any` and `std::optional` passes it its caller's, so with
  `-fno-exceptions` a failed `v as int` reports the line of the cast;
  upstream's names the line inside `Throw`.
- `as` for `std::variant` is constexpr, as `is` is, so a `==` function can
  read an alternative, `v as int`, in a constant evaluation; upstream's is
  not. It and `as` for `std::optional` record whether they found the value
  in a flag rather than by comparing its address with null, which GCC cannot
  evaluate for a temporary in the initializer of a constant.
- `as` a type with a `value_type` that the operand narrows to, such as
  `x as std::optional<u8>` for an `int x`, is "No safe 'as' cast available";
  upstream's returns two types from one function, an unclear error.
- `range` has no constructor template for a last of another type: the
  deduction guide deduces the common type, which the one constructor converts
  both bounds to, so `start ..< 5` for an `i64 start` compiles; upstream's
  template constructor delegates to itself when the last's type is not the
  common type.
- `range`'s iterator subtracts as `end - begin` is the range's size, so
  `std::distance` and a container constructed from two iterators work, and
  `n + it` is `it + n`; the iterators of `range` and `args` step back on
  `it--`. Upstream's `end - begin` is the negated size, its `n + it` does not
  compile, and its `it--` steps forward.
- A `range` of arithmetic bounds whose last is before its first is empty,
  and its iterator stops at the last, so a floating-point range holds each
  `first + i` before the last and its size counts them; upstream's steps
  until it equals the last, so `5 ..< 2` and `0.5 ..< 3.0` never end.
- A `range` of a type without a default constructor, such as a user
  iterator, compiles: its iterator is default constructible when the type
  is, and a value out of the range is `T{}` when the type is default
  constructible and the last otherwise; upstream's default-initializes the
  iterator's bounds.
- `pb as *D` for a pointer `pb` to a polymorphic base of `D` is
  `dynamic_cast<D*>(pb)`, as expressions.md's table says; upstream's `as_`
  rejects it as an unsafe pointer conversion, and its `as` compares the
  pointees as references, which `std::is_base_of_v` never relates.
- `p is *T` tests the pointee as `p* is T` does whatever the cv-qualifiers
  of `T`, so a `*int` is a `*const int` as a `*D` is a `*const D`, and a
  `*void` is a `*void` (or `*const void`) and no other pointer. A test that
  is static for the pointee, as for the same type or a base, holds whatever
  `p` holds, also null; only a downcast tests a non-null `p` at run time.
  Upstream's `p is *const int` is false for a `*int`, its test of a null
  pointer is false, and its `pv is *int` dereferences the `void*`, which
  does not compile.
- `x as bool` of an integer other than `bool`, also a literal, is a static
  assertion that suggests `x != 0`; upstream's checks an `i8` at run time,
  rejects a `u8` with "No safe 'as' cast available" and an `i32` as
  narrowing.
- `as<C, x>()` of an integer constant takes a floating-point `C` that holds
  `x` exactly, so `5 as double` is `5.0`; upstream's rejects it as narrowing.
- `as` a polymorphic class that is no base of the operand's class, a
  cross-cast, is `dynamic_cast`, which throws `std::bad_cast` for a
  reference and is null for a pointer, as for a downcast; upstream's has no
  `as` for it.
- `out` has a move constructor that joins the chain of the `out` it is moved
  from, so the `out` argument that a UFCS call such as `x.f(out b)`
  forwards shares the construction state of the temporary the call
  expression holds, and that temporary undoes the construction when its full
  expression throws after the call returns, as for a direct call; upstream's
  forwarded copy keeps the state, so `a = (x.f(out b));` with a throwing
  conversion leaves `b` constructed.
- `assign_braced(m, x)` sets a member from its default initializer of one
  value, `m: M = (x)`: `m = x` when `M` is assignable from `x`, else
  `m = M{x}`, so a generated assignment sets a `std::atomic<int> = (4)` and a
  `std::chrono::seconds = (2)` member alike.
- `assign_one(m, x)` assigns one value `m = (x)`: `m = x` when `x` is an
  `M` or of a class derived from `M`, as `braced<M>(x)` copies it, so
  `v = (w)` for a `std::vector<std::any>` `w` copies it rather than
  assigning a one-element list; else `m = {x}` when it compiles, which
  rejects narrowing; else `m = x` for an `x` not of arithmetic type, as for
  an assignment template; else `m = M{x}`, which may call an explicit
  constructor, as `m: M = (x)` does.
- `braced<T>(x)` initializes a `T` from one value: `T(x)` when `x` is a `T`
  or of a class derived from `T`, else `T{x}`, so `x: std::vector<std::any> = v` copies `v` rather than
  making a one-element vector, while narrowing stays rejected and an explicit
  constructor may be called. A reference `T` binds `x`, an lvalue reference
  only an lvalue, as GCC's `T{x}` does not.
- `braced_constant<T>{x}` returns a constant `x` as a `T` that may be a
  reference: a reference binds `x` as `braced<T>(x)` does, and another `T`
  is `T{x}`, so a constant that fits narrows, as `braced`'s does not.
- `unique.new<T>(x)` and `shared.new<T>(x)` construct `T(x)` from one value
  that is a `T` or of a class derived from `T`, as `braced` does, so
  `unique.new<std::vector<std::any>>(v)` copies `v`; upstream's `T{x}` makes
  a one-element vector.
- With `CPP2_NO_RTTI`, `as_` reports a downcast of a polymorphic class, or of
  a pointer to one, as one it cannot check, since `-fno-rtti` disables
  `dynamic_cast`; upstream's `Dynamic_cast` then returns `nullptr`, which
  does not compile as the reference that `pa* as D` returns. So does `is` for
  a polymorphic class that is not the operand's type or a base of it, as in
  `pa* is D`, where upstream's `Dynamic_cast` reports a violation of
  `type_safety` that names `as` when the test runs.
- `x is T` for a `std::any` tests `std::any_cast`, which needs no RTTI, so
  it compiles with `CPP2_NO_RTTI`; upstream's compares `std::any::type()`
  with `typeid`, which `-fno-rtti` disables.
- `x is T` ignores the top-level cv-qualifiers of `T` and of the type of
  `x`, so `x is const int` is true for an `int x`, and `vp is *int` for a
  `volatile int* vp`; upstream's are false. So do `is` and `as` for an
  alternative of a `std::variant`, so `v as int` returns the `const int` of
  a `std::variant<const int, double>`, which upstream's does not compile.
- `to_string(x)` converts a `bool` alone as `true` or `false`, a
  `std::integral_constant`, such as the `std::true_type` that `x is T` may
  return, by its value, also with a format specification, and a class with a
  member `to_string()` by it, before trying `std::to_string` and
  `operator<<`. Upstream's converts anything that `bool{x}` accepts as a
  `bool`, such as a class with an explicit `operator bool`, and cannot format
  an `integral_constant`.
- `assert_not_zero` checks a divisor when both operands are integers or
  convert to one (`integer_division_operand`): an enum or a class such as
  `std::atomic<int>`, converted once by `+x`, the value it returns being
  what is divided by, or a `std::chrono::duration` of an integer, compared
  with its `zero()`. `assert_in_bounds` converts an index of such an enum or
  class once and checks it. Upstream's check only integers.
- `x is (v)` calls `x.op_is(v)` when the class of `x` has an `op_is` member,
  a function or a member template, that takes `v`; upstream's tests the
  reference type `decltype(x)` for the member, so it never calls it.
- `x is (pred)` for a `std::optional` or `std::expected` `x` is `pred` of
  the value `x` holds, false when it holds none, as for a `std::variant`,
  unless the parameter of `pred` is of the type of `x`; upstream's passes `x`
  itself to `pred`, so a predicate on the value is false.
- A value `is(x, value)` that can never match, which no `op_is`,
  predicate call or `==` takes, returns `std::false_type`; for a `std::any`,
  that includes an array or `std::any` value. `is_value(x, value)`, which
  the translator emits outside templates, static_asserts that it is not.
  Upstream's returns `false`.
- `type_is<X, T>()` is the translator's `T is X` for a type `T`: whether
  `x is X` is statically true for an `x` of type `T`, and for `void`,
  whether `X` is `void`; for a constant `T`, as in a type, it is `T is X`.
  Upstream has no type subjects.
- `impl::concat({a, b, c})` joins the pieces of an interpolated string
  literal from one braced list, which evaluates them left to right, so
  `"(next())$ (next())$"` is `1 2`; upstream's `a + b + c` leaves their
  order unspecified, and GCC gives `2 1`.
- `to_string(x)` of a type with no conversion to text calls
  `no_text_conversion<X>()`, which is `[[deprecated]]`, so the compiler warns
  where the value is converted, and still returns the "(customize me ...)"
  text; upstream's returns it silently.
- `CPP2_SOURCE_LOCATION_NONE_AS` passes an empty location to `as_`, which
  lowering emits for an `as` in a `requires` clause or a type: Clang cannot
  mangle the default `std::source_location::current()` in a template's
  signature ("cannot yet mangle expression type SourceLocExpr").
- `as<C, literal>()` constructs a type `C` that declares `cpp2_newtype_rep`
  (a `@newtype`, `@quantity` or `@unit` type of experiment `newtype`) from a
  literal when `C{literal}` is valid, so `7 as Count` works. No other type
  declares the name, so the overload does not change existing programs.
- `as_<C>(x)` for an `x` of a type that declares `cpp2_newtype_rep` as `C`
  is `static_cast<C>(x)`, its explicit conversion function, so `n as U` of a
  `@newtype<U>` is not `U{n}`, which for a `U` such as
  `std::vector<std::any>` makes `n` its one element.
- `cmp_less_literal` and its siblings, which experiment
  `nonnegative-literal-comparisons` emits for a comparison with a
  non-negative decimal literal (`s > 0`): they reject `bool` operands as
  `cmp_less` does, but not mixed signedness, since such a literal converts to
  either signedness without changing its value, and `-Wsign-compare` is off
  inside them.
- `finally_presuccess`'s destructor is `noexcept(false)`: a `return` with a
  value checks the postconditions there, after the value is computed, so a
  violation handler that throws, as contracts.md allows, throws from the
  function rather than calling `std::terminate`; the checks are released
  also then. A check that `run()` makes before a `return` holds what the
  handler throws for the destructor to throw, so that it leaves the
  function rather than reaching a handler of a `try` in its body.
- `is` and `as` for an `@adt` type (experiment `adt`), a type with a
  `cpp2_adt_value()` returning a `std::variant`, look through it to that
  variant; `as` only to one of the variant's alternatives, so any other
  conversion is the general `as`, and `is` the type itself or a base is
  statically true. They must be declared before `as_` for `x as T` to find
  them.
- `destructurable<T, N>`, which experiment `patterns` tests before a tuple
  pattern of `N` names `is (a, b)` takes the subject apart: `T` is
  tuple-like, an array or an aggregate with `N` elements.
- `CPP2_UFCS(f)(obj)(args...)` is curried: `ufcs_function` holds the lambda
  that `CPP2_UFCS(f)` generates and `ufcs_receiver` the object, so the
  object is evaluated before the arguments, as in a member call. A checked
  subscript `CPP2_ASSERT_IN_BOUNDS(x, i)` is `in_bounds(x)[i]`, evaluating
  `x` before `i` as `x[i]` does. Upstream's `CPP2_UFCS(f)(obj, args...)`
  and `assert_in_bounds(x, i)` leave the order unspecified; code it
  generates does not compile with this `CPP2_UFCS`.
- The concept `not_lvalue_reference<T>`, which a deduced `move` parameter
  is constrained by, so overloads that differ by another constraint are
  ordered by subsumption.
- `bound_value<P>(x)`, the value that experiment `patterns` binds for
  `is P as c` and `is P(a, b)`: `x as P` for a type `P`, and `x` itself
  for a template `P`, whose `is` tests the type of `x`. Without RTTI, a
  downcast of a polymorphic type is the static assertion that `x as P` is.

Differences in `cpp2regex.h`, collected in `regex.patch`, which follow Perl's
matching rules and go with the matchers that
`src/regex_metafunction.cpp` generates, and call `CPP2_UFCS` curried:

- A lazy quantifier backtracks into its repetitions as a greedy one does, and a
  possessive one takes the first greedy match; upstream's take each
  repetition's first match only, so there `(?:a|ab)+?c` does not match `abc`.
- A repetition that matches nothing ends the loop, also at the end of the
  string, so `(a?)+?b` does not loop forever, as upstream's does, and
  `(a?)?` matches `""` with group 1 set.
- A backreference to a group that has not matched fails.
- `^`, `$` and `\Z` test the position in the forward string, so they also work
  in a lookbehind, and `^` with the `m` flag does not match after a newline
  that ends the string.
- A search tries every position also for a pattern with `\G`, which the
  generated matcher checks as an assertion, so there is no
  `matcher::is_start_match`.
- `search`, `match` and `find_all` with a string and a `start` search the
  string from `start` as Perl does from pos(): `^`, `\A`, `\b` and lookbehind
  see the text before `start`, group positions count from the start of the
  string, and `\G` (`search_start_token_matcher`) matches at `start`, or for
  `find_all` where the previous match ended, as Perl's `//g`.
- `range_token_matcher::match_fixed` repeats an element of a fixed width that
  cannot backtrack or set a group in a loop, so only the tail recurses; the
  generated matcher calls it for such an element, so `a*b` does not exhaust
  the stack on a long input, as upstream's recursion once per repetition does.
- `match` passes the matcher an end function that succeeds only at the end of
  the string, so it backtracks until a match ends there; upstream checks the
  end of the first match only, so there `a|ab` does not match `ab`.
- `find_all` continues after an empty match, as Perl's //g: the next match may
  not be empty at the same position. Upstream stops at the first empty match.
- `find_all` takes its function by forwarding reference and calls it as an
  lvalue, so a `mutable` function expression, as one that changes a capture,
  can be passed; upstream's takes it by `const&`, which cannot call one.
- A `start` position is compared with `std::cmp_less`, so it may be signed;
  upstream's comparison rejects an `int`, so `find_all(f, str, start)` does
  not compile. `start` and `start + length` are clamped to the string, and a
  negative `length` is an empty range; upstream reads before the string for a
  negative `start`, and searches past the end of the range for a negative
  `length`.
- A group is opened (`open_group`) and closed (`close_group`); its match
  changes only when it closes, so a backreference inside the group sees its
  previous repetition. A generated function that fails restores the groups
  as they were on entry, so there are no group reset functions.
- `search`, `match` and `find_all` fail at once when the text from the start
  position lacks `matcher::__cpp2_required()`, the characters that every
  match holds, as Perl's required-substring check (`has_required`).
- `group`, `group_start` and `group_end` with a name pass the context to
  `matcher::get_named_group_index`, which returns the leftmost group of the
  name that is set, as in Perl, and a name that no group has is a contract
  violation "no group named '...'"; upstream's returns the first group of the
  name and reads index -1 for an unknown name.

`cpp2taylor.h` differs only in calling `CPP2_UFCS` curried, collected in
`taylor.patch`.

`cpp2units.h` is this project's own: the `cpp2::quantity` template that `@unit`
types alias (docs/EXPERIMENTS.md), included when a file uses `@unit`.

`cpp2checked.h` is this project's own: the `cpp2::checked_*` helpers of
experiment `checked-arithmetic`, included after `cpp2util.h` when the
generated Cpp1 calls one or names `arithmetic_safety`.

`cpp2lazy.h` is this project's own: the `cpp2::lazy<T>` holder of experiment
`lazy`, included when a file declares a lazy object.

`cpp2comprehension.h` is this project's own: the `cpp2::comprehend` overloads
of experiment `comprehension`, included when the generated Cpp1 calls one.

This project's headers include no standard header after `cpp2util.h`'s
`import std.compat;` (`-import-std`), which GCC cannot compile.

To update, copy upstream's `include/*.h` here and run `patch -p2 < upstream.patch`,
`patch -p2 < experiments.patch`, `patch -p2 < regex.patch` and `patch -p2 < taylor.patch` in this directory.
