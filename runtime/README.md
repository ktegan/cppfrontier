# Cpp2 runtime

The headers that generated Cpp1 includes. `cpp2util.h` and its companions
`cpp2regex.h`, `cpp2taylor.h` and `cpp2ad_stack.h` are copied from
upstream cppfront `include/` (checkout 66eb614) so that language experiments can
change the runtime too; the others are this project's own. `cpp2try.h` holds
the `try-operator` experiment's `cpp2::try_hold` and `cpp2::try_failure`
(docs/EXPERIMENTS.md), included when lowering hoists a `?` operand.
`cpp2borrow.h` spells the `invalidated-view` check's borrow attributes as
macros for Cpp1 headers, and `borrow-rules.txt` is the standard library's
borrow rules that the check loads unless `-no-default-borrow-rules`
(docs/language/invalidated-view.md).

Differences from upstream in `cpp2util.h`. Those through `bound_value` are
collected in `upstream.patch` for submission upstream, the rest in
`experiments.patch`;
`tools/runtime-patches.sh` checks that the patches reproduce the headers:

- `CPP2_ASSERT_IN_BOUNDS_IMPL` builds its message only when the check fails, so
  a bounds-checked subscript can be evaluated in a constant expression. It
  compares only a signed index with 0, so a `bool` index compiles without
  GCC's warning that `0 <= b` is always true, which upstream's gives.
- `CPP2_ASSERT_IN_BOUNDS_IMPL` does not check a container with a `key_type`,
  such as `std::flat_map`, whose random-access iterators upstream's check
  takes for a sequence's, so `m[5] = 1` on an empty map reports a bounds
  violation.
- `to_owned(x)` copies `x` and what a `std::string_view` or `std::span`
  refers to: a `std::string`, a `std::vector`, or a copy of `x`.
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
- `contract_group` has `get_handler()`, which returns the handler that
  `set_handler` installed, as contracts.md documents. Its `report_violation`
  and `enforce` are `const`, so a group declared with `==` or a member group
  in an `in this` function, `pre<g>(x > 0)`, reports; upstream's do not
  compile there. Its `report_violation`,
  and so `enforce`, and a failed bounds check call
  `contract_violation_in_constant_evaluation()` in a constant evaluation,
  so the compiler names that call, as for a contract, where upstream's
  reads the group, which "is not usable in a constant expression": a
  narrowing `as`, a division by zero or a subscript out of bounds.
- `CPP2_SOURCE_LOCATION_CAPTURE` and `CPP2_SOURCE_LOCATION_CAPTURED` capture
  the source location where a lambda is created and pass it to
  `impl::report_violation_at(group, msg, where)`, which passes it on to a
  group whose `report_violation` takes one, so a constructor's precondition,
  checked in a lambda in its member initializers, reports the constructor
  rather than the lambda.
- `deferred_init` holds its object in a union member rather than a byte
  array, and constructs it with `std::construct_at` in a constant evaluation,
  which cannot use placement new; `out` reads `std::uncaught_exceptions()`
  only at run time. So a named return value, a local initialized later and
  an `out` argument work in a `==` function evaluated at compile time.
- `as` for `std::variant`, `std::any`, `std::optional` and `std::expected` does not apply when
  the target is the operand's own type, so `v as V` is the general `as`,
  which returns `v`; upstream finds both overloads and the call is ambiguous.
  Nor does the general `as` construct `C{x}` from a `std::any` that can hold
  a `C`, so `a as std::vector<std::any>` is the vector `a` holds; upstream's
  call is ambiguous. `as` a type that a `std::optional` or `std::expected`
  cannot hold, as `o as bool` or `o as std::any`, is a static assertion that suggests
  `o.has_value()` or `(o as V) as T`, and `o is bool` is `std::false_type`,
  so an `inspect` leaves out such an alternative; so is `as` a type that is
  no alternative of a `std::variant`, as `v as bool` or `v as std::any`,
  which suggests `(v as A) as T`, and `v is T` for such a `T` is
  `std::false_type`. Upstream's call is ambiguous where `C{x}` constructs
  and throws otherwise, and its `e as bool` of a `std::expected<bool, E>` is
  `has_value()`, not the value.
  A `std::optional` or `std::expected` holds its value type and its bases,
  and its `as` keeps the value category of the operand, so `inout` and
  `move` arguments take `e as T`, and `e is T` is whether `e as T` returns
  a value; upstream's `e as T` is the const value, and its `e is T` is true
  only for the value type itself. So `o as D` for a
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
  comparison category does not compare with.
- `cmp_less_literal` and its siblings, which lowering emits for a comparison
  with a non-negative literal of a signed type (`s > 0`), reject `bool`
  operands as `cmp_less` does, but not mixed signedness, since such a literal
  converts to either signedness without changing its value. For a constant
  `N` declared `==` to an integer literal lowering emits
  `cmp_less_literal<decltype(N)>(s, N)`, which is `cmp_less` when `N` is
  unsigned.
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
- `as_<C>(x)` of an `@enum` or `@flag_enum` value (a type with an integer
  `get_raw_value()` and an explicit conversion to its type) and an integer
  type `C` other than `bool` is `as_<C>(x.get_raw_value())`, so `c as int` of
  an `@enum<u8>` widens; upstream's takes neither `c as u8` nor `c as int`.
- `string_util::split_string_list`, which a `@flag_enum`'s `from_string`
  calls, tests each character with `std::isalnum` as an `unsigned char`, so
  a byte outside ASCII separates names; upstream's passes a `char`, which is
  undefined for a negative value.
- `Throw` takes the location to report, and `as` for `std::variant`,
  `std::any`, `std::optional` and `std::expected` passes it its caller's, so with
  `-fno-exceptions` a failed `v as int` reports the line of the cast;
  upstream's names the line inside `Throw`, and its `e as int` of a
  `std::expected` holding an error calls `e.value()`, which aborts
  without a message. With `-fno-rtti` too, its
  message names the exception's type without the reference,
  `std::bad_variant_access`; upstream's names `std::bad_variant_access&&`.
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
  and a floating-point range holds each `first + i` before the last, or at
  most the last for `..=`, counted exactly: its iterator steps an index from
  0 to the size, so it also steps back, and `end - begin` is the size;
  upstream's steps until it equals the last, so `5 ..< 2` and `0.5 ..< 3.0`
  never end. A range of integer or floating-point bounds whose size does
  not fit in a `std::ptrdiff_t` is a `bounds_safety` violation in the
  constructor; upstream's `ssize()` of `0u ..< u64max` is -1 and of
  `i64min ..< i64max` overflows. A range stores its bounds without cv qualifiers, so a
  `const_iterator` steps; upstream's of a floating-point or iterator range
  does not compile.
- A `range` of a type without a default constructor, such as a user
  iterator, compiles: its iterator is default constructible when the type
  is, and a value out of the range is `T{}` when the type is default
  constructible and the last otherwise; upstream's default-initializes the
  iterator's bounds.
- `contains(r, x)` tests `first <= x && x < last` of the half-open range, so
  `(a ..< b).contains(x)` of a forward iterator with `<` compiles; upstream's
  tests `x <= r.back()`, which steps the last back with `--`. Integer bounds
  and values compare by value with `std::cmp_less_equal` and
  `std::cmp_less`, also of mixed signedness, so `(-5 ..< 5).contains(u)` is
  true for a `u64 u` of 3; upstream's converts the negative bound to
  unsigned, so it is false.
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
  narrowing; and so is `p as bool` of a pointer, which suggests
  `p != nullptr`, where upstream's rejects it as narrowing.
- `as<C, x>()` of an integer constant takes a floating-point `C` that holds
  `x` exactly, so `5 as double` is `5.0`; upstream's rejects it as narrowing.
  The test compiles a shift only where it is narrower than the integer type,
  so Clang's `-Wshift-count-overflow` is quiet.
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
  a one-element vector. For an array of unknown bound `T`, they allocate
  one element per value, `new E[n]{args...}`, as `T{args...}` would hold,
  where upstream's `new T{args...}` does not compile with Clang.
- With `CPP2_NO_RTTI`, `as_` reports a downcast of a polymorphic class, or of
  a pointer to one, as one it cannot check, since `-fno-rtti` disables
  `dynamic_cast`; upstream's `Dynamic_cast` then returns `nullptr`, which
  does not compile as the reference that `pa* as D` returns. So does `is` for
  a polymorphic class that is not the operand's type or a base of it, as in
  `pa* is D`, where upstream's `Dynamic_cast` reports a violation of
  `type_safety` that names `as` when the test runs.
- `x is D` for a class `D` derived from the class of `x`, which has no
  virtual function, is a static assertion that it cannot test the downcast,
  as `x as D` does not compile; upstream's is false, also when `x` is a `D`.
- `x is T` for a `std::any` tests `std::any_cast`, which needs no RTTI, so
  it compiles with `CPP2_NO_RTTI`; upstream's compares `std::any::type()`
  with `typeid`, which `-fno-rtti` disables.
- `x is T` ignores the top-level cv-qualifiers of `T` and of the type of
  `x`, so `x is const int` is true for an `int x`, and `vp is *int` for a
  `volatile int* vp`; upstream's are false. So do `is` and `as` for an
  alternative of a `std::variant`, so `v as int` returns the `const int` of
  a `std::variant<const int, double>`, which upstream's does not compile.
- `to_string(x)` converts a `bool`, a bit reference (a class that converts
  to `bool` and has `flip()`, such as a `std::vector<bool>` or
  `std::bitset` element) alone as `true` or
  `false`, also with a format
  specification, `nullptr` as `nullptr`, a `std::atomic` as the value it holds, also with a format
  specification (`cpp2util.h` includes `<atomic>` for it), a `std::integral_constant`, such as the
  `std::true_type` that `x is T` may return, by its value, also with a format specification,
  a type that `std::format` formats as `std::format("{}", x)`, as with a
  format specification, other than a range with a member or free
  `to_string` or an `operator<<` of its own, which converts by that, also
  with a format specification, before a class with a
  member `to_string()` by it, and else by a free `to_string` that
  argument-dependent lookup finds, that is no template and that takes
  exactly the value's type (not a base class), before trying `std::to_string` and
  `operator<<`, and else an enumeration, such as `std::byte`, by its
  underlying integer, also with a format specification, a `char8_t`, `char16_t`, `char32_t` or `wchar_t` as its
  character encoded in UTF-8, and a `std::reference_wrapper` as the value it refers to,
  also with a format specification. A value of a type that has no
  `std::formatter`, such as a `std::optional` or a class with a
  `to_string()`, is converted to text and
  the format specification applied to the text, so width, fill and
  alignment work. A `std::pair` or `std::tuple` that `std::format` formats
  is `std::format("{}", x)`, `(1, "a")`, as in a range, also without a
  format specification.
  Upstream's converts anything that `bool{x}` accepts as a
  `bool`, such as a class with an explicit `operator bool`, cannot format
  an `integral_constant` or a type without a `std::formatter`, prints the
  other character types as numbers, does not call a free `to_string` and
  formats a `std::pair` or `std::tuple` without a format specification as
  `(1, a)`, prefers `operator<<` to a `std::formatter` without a format
  specification, and converts an `enum class` or `std::byte` as
  "(customize me ...)";
  its `std::atomic<double>` is `std::to_string` of the value, six decimals.
- `assert_not_zero` checks a divisor when both operands are integers or
  convert to one (`integer_division`): an enum or a class such as
  `std::atomic<int>`, converted once by `+x`, the value it returns being
  what is divided by, or a `std::chrono::duration` of an integer, compared
  with its `zero()`; operands that declare the operator for themselves,
  other than a duration's, are passed on unchecked (`declares_division`
  looks for one taking them as `const`, so not `operator/(R&, R&)`). `CPP2_ASSERT_NOT_ZERO_OP`
  names the operator, `/`, `%`, `/=` or `%=`; upstream's
  `CPP2_ASSERT_NOT_ZERO`, which does not, passes on operands that declare
  any of them. `assert_in_bounds` converts an index of such an enum or
  class once and checks it, unless an `operator[]` takes the class itself
  (`converts_only_to`). Upstream's check only integers.
- `fold_divisor(d)` marks the operand after `...` of a fold over `/`, `%`,
  `/=` or `%=`, whose division checks it with the type of its dividend, and
  a left fold `(... / xs)` begins with `no_dividend`, which the first
  element replaces unchecked. Upstream checks no fold.
- `x is (v)` calls `x.op_is(v)` when the class of `x` has an `op_is` member,
  a function or a member template, that takes `v`; upstream's tests the
  reference type `decltype(x)` for the member, so it never calls it.
- `x is (pred)` for a `std::optional` or `std::expected` `x` is `pred` of
  the value `x` holds, false when it holds none, as for a `std::variant`,
  unless the parameter of `pred` is of the type of `x`; upstream's passes `x`
  itself to `pred`, so a predicate on the value is false. For a `std::any`,
  a `pred` that does not take the `std::any` is `pred` of a value of its
  parameter's type that `x` holds, false when it holds none; upstream's
  compares `x` with `pred` and is false. A named function whose parameter
  is the type of such an `x` is its predicate; upstream's call is ambiguous.
- A value `is(x, value)` that can never match, which no `op_is`,
  predicate call or `==` takes, returns `std::false_type`; for a `std::any`,
  that includes an array or `std::any` value. `is_value(x, value)`, which
  the translator emits outside templates, static_asserts that it is not;
  like `is`, it takes a generic function as the predicate, `x is (pred)`.
  Upstream's returns `false`.
- `type_is<X, T>()` is the translator's `T is X` for a type `T`: whether
  `x is X` is statically true for an `x` of type `T`, and for `void`,
  whether `X` is `void`; for a constant `T`, as in a type, it is `T is X`.
  A downcast or a cross-cast, `B is D`, is false without instantiating the
  test `x is D`, so it compiles with `CPP2_NO_RTTI`.
  Upstream has no type subjects.
- `impl::concat({a, b, c})` joins the pieces of an interpolated string
  literal from one braced list, which evaluates them left to right, so
  `"(next())$ (next())$"` is `1 2`; upstream's `a + b + c` leaves their
  order unspecified, and GCC gives `2 1`. A literal piece is the whole
  array, so `"a\0b(x)$"` keeps its null character and the `b`, which
  upstream's `"a\0b" + ...` drops.
- `to_string(x)` of a type that `std::format` formats, such as a range, is
  `std::format("{}", x)`, so `(v)$` is `[1, 2, 3]` as `(v:)$` is; upstream's
  is "(customize me ...)".
- `to_string(x)` of a floating-point value is `std::format("{}", x)`, the
  shortest text that reads back as the same value, so `(0.1f)$` is `0.1`,
  `(1.0)$` is `1` and `(1e100)$` is `1e+100`; upstream's `std::to_string`
  prints six decimals, `0.100000`, `1.000000` and the 101 digits of `1e100`.
- `to_string(x)` of a type with no conversion to text calls
  `no_text_conversion<X>()`, which is `[[deprecated]]`, so the compiler warns
  where the value is converted, and still returns the "(customize me ...)"
  text; upstream's returns it silently. A `std::variant`'s `std::monostate`
  alternative is "(empty)" without converting the `std::monostate`, so the
  compiler does not warn; upstream converts it, unused, as "(customize me ...)".
- `is<C>(x)` and `type_is<C, T>()` also take a template `C` of values only,
  as `Val: <N: int> type`, so `x is Val` tests whether `x` is a `Val<N>`;
  upstream's take only templates of types and of a type and one value.
- `cmp_*`'s mixed-sign `static_assert` accepts an unsigned integer narrower
  than `int`, which promotes to `int` and so compares by value with either
  signedness, as `u < i` for a `u8 u` and an `int i`; upstream's rejects it.
- `CPP2_SOURCE_LOCATION_NONE_AS` passes an empty location to `as_`, which
  lowering emits for an `as` in a `requires` clause or a type: Clang cannot
  mangle the default `std::source_location::current()` in a template's
  signature ("cannot yet mangle expression type SourceLocExpr").
- `destructurable<T, N>`, which is tested before a tuple pattern of `N`
  names `is (a, b)` takes the subject apart: `T` is tuple-like, an array or
  an aggregate with `N` elements.
- `bound_value<P>(x)`, the value that a pattern `is P as c` or `is P(a, b)`
  binds: `x as P` for a type `P`, and `x` itself for a template `P`, of any
  kind `is` takes, whose `is` tests the type of `x`. Without RTTI, a
  downcast of a polymorphic type is the static assertion that `x as P` is.
- `as<C, literal>()` constructs a type `C` that declares `cpp2_newtype_rep`
  (a `@newtype`, `@quantity` or `@unit` type of experiment `newtype`) from a
  literal when `C{literal}` is valid, so `7 as Count` works. No other type
  declares the name, so the overload does not change existing programs.
- `as_<C>(x)` for an `x` of a type that declares `cpp2_newtype_rep` as `C`
  is `static_cast<C>(x)`, its explicit conversion function, so `n as U` of a
  `@newtype<U>` is not `U{n}`, which for a `U` such as
  `std::vector<std::any>` makes `n` its one element. For an arithmetic
  `cpp2_newtype_rep` and an arithmetic `C`, it is `as_<C>` of that
  conversion, so `c as i64` of a `@newtype<i32>` widens and a narrowing
  `as` is rejected.
- `finally_presuccess`'s destructor is `noexcept(false)`: a `return` with a
  value checks the postconditions there, after the value is computed, so a
  violation handler that throws, as contracts.md allows, throws from the
  function rather than calling `std::terminate`; the checks are released
  also then. A check that `run()` makes before a `return` holds what the
  handler throws for the destructor to throw, so that it leaves the
  function rather than reaching a handler of a `try` in its body.
- `is` and `as` for an `@adt` type, a type with a
  `cpp2_adt_value()` returning a `std::variant`, look through it to that
  variant; `as` only to one of the variant's alternatives, so any other
  conversion is the general `as`, and `is` the type itself or a base is
  statically true. They must be declared before `as_` for `x as T` to find
  them.
- `CPP2_UFCS(f)(obj)(args...)` is curried: `ufcs_function` holds the lambda
  that `CPP2_UFCS(f)` generates and `ufcs_receiver` the object, so the
  object is evaluated before the arguments, as in a member call. The call is
  `[[gnu::no_dangling]]` where GCC has it, so GCC's -Wdangling-reference does
  not take a reference it returns for one into these temporaries; it does not
  check a call of upstream's lambda either. A checked
  subscript `CPP2_ASSERT_IN_BOUNDS(x, i)` is `in_bounds(x)[i]`, evaluating
  `x` before `i` as `x[i]` does. Upstream's `CPP2_UFCS(f)(obj, args...)`
  and `assert_in_bounds(x, i)` leave the order unspecified; code it
  generates does not compile with this `CPP2_UFCS`.
- The concept `not_lvalue_reference<T>`, which a deduced `move` parameter
  is constrained by, so overloads that differ by another constraint are
  ordered by subsumption.
- `assign_default(m)` assigns the default value `m = ()`: `m = M{}`, rather
  than what `{}` converts to, else `m = {}`, for a proxy such as
  `std::vector<bool>`'s element, which has no default value of its own.
  `assign_one(m, x)` takes such a proxy too.
- `deferred_init<T>` of a reference `T`, a local or named return value
  without an initializer whose type the translator cannot see is a
  reference, such as `decltype(v.front())`, is a static assertion that a
  reference is bound where it is declared, which the Cpp1 compiler reports
  before the reference member of its union.
- `member_hash<T>`, the base of the `std::hash` specialization the
  translator emits for a `@hashable` type: it calls `x.hash()`, compiled
  where it is called, so the specialization can follow the type's forward
  declaration. Upstream emits no specialization.
- `in<T>` of a reference type `T` is `T`, so an `in` parameter of type
  `cpp1_rvalue_ref<U>` is a `U&&`, matching a Cpp1 signature as that alias
  is meant to; upstream's is `U const&` collapsed to `U&`.
- `assign_operand<B>(x)` is the operand by which an assignment sets a base
  from one value, `B::operator=(assign_operand<B>(x))`: `x` when `B` is
  assignable from it, else `B{x}`, as `assign_braced` sets a member, so a
  polymorphic base, which has no converting assignment, is set through its
  explicit constructor. For an abstract `B`, which `B{x}` cannot construct,
  it is a static assertion that suggests `B = _;`.
- `as_<C>(p)` of a raw pointer `p` to a `std::unique_ptr` or
  `std::shared_ptr` `C` is a static assertion: taking ownership is not a
  conversion, so it suggests `std::unique_ptr<T>(p)`; upstream's constructs
  `C{p}`, which deletes an object it does not own.
- `assigned_type<M>` is the type of the value by which a generated
  assignment sets a member from a list, `m = assigned_type<M>{a, b}`: `M`,
  or the `value_type` of an `M` without a move assignment that is assignable
  from its `value_type`, so a
  `std::atomic<int>` member, also through an alias or a template parameter,
  is set to `int{a, b}`.
- `cpp2::owns_data<T>` and `cpp2::impl::owner<T>` say whether a value of
  `T` owns all the data it refers to: never a reference, a pointer other
  than a function pointer, an iterator or another class with a unary `*`
  and a `++`, a standard view or a function object; standard containers, `std::optional`, `std::variant`, tuples and
  smart pointers as their arguments, a smart pointer to a non-final class
  with a virtual function as an unknown class unless `owns_data` describes
  that class; a Cpp2 type as the types its
  `__cpp2_data = data_of<...>` lists; another class template as its type
  arguments; any other class does. A program specializes `owns_data<C>`
  as `std::true_type`, `std::false_type` or with `using data =
  cpp2::impl::data_of<M...>;`. `known_owner<T>` (experiment
  `owning-last-use`) takes an unknown class not to own; `any_owner<H...>`
  owns when one of `H` does. `last_use<H...>(s)` moves `s` when each `H`
  owns, else returns it as an lvalue; `last_use_forward<D, H...>` forwards
  as `D`; `last_use_argument<H...>`, for a `move` argument, and
  `last_use_move_only<H...>`, for a move-only argument a callee may copy,
  move, with a static assertion, `move-argument-held` or `move-only-held`,
  unless each owns. Upstream has none of these.
- `guard<T>` holds a `T` until the end of its scope: neither copyable nor
  movable, with an `operator*` that returns an lvalue also of an rvalue
  guard, so no last use moves the `T` out of it.
- With `CPP2_POISON_LAST_USE_MOVES`, a test-only mode of
  `tools/poison-last-use.sh`, `cpp2::impl::poison_move(x)` and
  `CPP2_POISON_FORWARD(x)`, which the script puts in place of the last-use
  moves of generated code, copy a non-polymorphic class value (move a
  move-only one) to an object that is never destroyed, reset the source to
  a default value whose storage is released, a string's characters
  overwritten first, and return the copy as an rvalue, so a view, iterator,
  pointer or reference still into the source dangles or reads different
  content under the sanitizers. A view that a callee taking the moved
  value by reference makes during the call points into the copy, which is
  never destroyed, so it does not dangle and the mode misses it. `poison_last_use`, `poison_last_use_forward`,
  `poison_last_use_argument` and `poison_last_use_move_only` are the `last_use` forms that poison when they
  move.
- Each static assertion message of the runtime begins `cpp2:<code>: `, so a
  tool recognizes it in the Cpp1 compiler's output. The codes are
  `abstract-base-assignment`, `as-bool-integer`, `as-bool-pointer`,
  `as-expected-value`, `as-narrowing`, `as-no-conversion`,
  `as-optional-value`, `as-raw-pointer-ownership`, `as-unsafe-pointer`,
  `as-variant-alternative`, `bool-ordering`, `comprehension-guard`
  (`cpp2comprehension.h`), `dangling-reference`, `downcast-not-polymorphic`,
  `downcast-without-rtti`, `gcc-version`, `incompatible-comparison`,
  `inout-last-use`, `int-to-string-base`, `is-value-incomparable`,
  `mixed-sign-comparison`, `move-argument-held`, `move-only-held`, `reference-without-initializer` and
  `ufcs-no-viable`. Upstream's messages have no code.
- A failed idiom is one error. After its static assertion, `as_<C>(x)`, and
  `as` of a `std::variant`, `std::optional` or `std::expected` that cannot
  hold `C`, return a `C` (`failed_value<C>()`), and `cmp_less` and its
  siblings of incompatible types return `false`, so the code that uses the
  value compiles; upstream's return nothing or `nonesuch`, whose use is
  another error, and its `as_` asserts again of an `as` that returns
  `nonesuch`.
- `CPP2_UFCS(f)`'s lambda makes the first of the calls `obj.f(args...)` and
  `f(obj, args...)` that compiles, or returns `ufcs_nonviable` when neither
  does, and the receiver's call is viable when the lambda's result is not
  `ufcs_nonviable`. The lambda has no requires-clause: Clang checks one
  without the enclosing function template's block-scope using-declarations,
  and takes a qualified name of a static and a non-static member overload in
  one as a call of the non-static one without an object. A call that neither
  form takes is the static assertion `cpp2:ufcs-no-viable`, or
  `cpp2:inout-last-use` when it compiles with the object as an lvalue, whose
  condition `ufcs_call_compiles<ufcs_local<"f">>` names the function in the
  error, and returns a `ufcs_failure`: a value that converts to any type and takes any
  operator, also as the object of a UFCS call or the operand of `as`,
  without another error. A
  `CPP2_UFCS_NONLOCAL` call, which lowering writes in requires-expressions
  and clauses and in namespace-scope function objects, has no such fallback,
  so a call that no form takes is not viable and a requires-expression of
  it is false. Upstream's local `CPP2_UFCS` lambda is unconstrained and its
  `CPP2_UFCS_NONLOCAL` lambda constrained, and a failed
  call is its static assertion followed by the errors of the member and
  non-member calls that the asserting branch repeats.
- `assert_not_null` also checks any other class `P` with a unary `*`, a test
  for `bool` and `p == P{}` that is not an iterator (`Nullable`), as P3081's
  `indirection_not_null`, so an observer pointer is checked as a raw one is:
  it must test true.
  The `bool` test leaves out a value wrapper such as `std::indirect`, whose
  `==` compares the values.
- `CPP2_ASSERT_IN_BOUNDS_IMPL` checks a container that has a size and is
  indexable by an integer (`impl::bounds_checked`), as P3081's
  `std::as_const(x)[2]`, where upstream's requires `std::begin(x) + 2`, so a
  `std::bitset` or a class with `size()` and `operator[]` but no iterators
  is checked. `cpp2::no_subscript_check<T>`, specialized as
  `std::true_type`, leaves out a class whose `size()` is not its index
  range. Upstream has no such trait.
- `unchecked_offset(p, n)` and `unchecked_difference(p, q)` are `p + n` and
  `p - q` of raw pointers, beside `unchecked_subscript(a, i)`, the support
  names that write the pointer arithmetic Cpp2 rejects. Upstream has
  neither.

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
  negative `length` is an empty range; the sum is not computed where it could
  overflow, so the largest `int` as `length` searches to the end. Upstream
  reads before the string for a negative `start`, searches past the end of
  the range for a negative `length`, and overflows `start + length`.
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

The matchers that `@regex` generates call functions that `regex.patch` adds,
such as `open_group` and `match_fixed`, so a `cpp2regex.h` translated from
upstream's `cpp2regex.h2` cannot replace this one.

`cpp2taylor.h` differs in calling `CPP2_UFCS` curried, and in its
construction and assignment from a list, `t: taylor<double, 2> = (1.0, 2.0)`,
setting the derivatives in order, where upstream's sets the first derivative
from each value in turn; collected in `taylor.patch`.

`cpp2units.h` is this project's own: the `cpp2::quantity` template that `@unit`
types alias (docs/EXPERIMENTS.md), included when a file uses `@unit`. A
division of an integer quantity, by a quantity or a scale, reports a divisor
of zero to `type_safety`, as a Cpp2 integer division does, also with
`-no-div-zero-checks`, which the header cannot see.

`cpp2checked.h` is this project's own: the `cpp2::checked_*` helpers of
`-checked-arithmetic`, included after `cpp2util.h` when the
generated Cpp1 calls one or names `arithmetic_safety`. Every arithmetic
operator lowers to a helper, which checks two integer operands and applies
the plain operator to any others.

`cpp2lazy.h` is this project's own: the `cpp2::lazy<T>` holder of experiment
`lazy`, included when a file declares a lazy object.

`cpp2comprehension.h` is this project's own: the `cpp2::comprehend` overloads
of experiment `comprehension`, included when the generated Cpp1 calls one.

This project's headers include no standard header after `cpp2util.h`'s
`import std.compat;` (`-import-std`), which GCC cannot compile.

To update, copy upstream's `include/*.h` here and run `patch -p2 < upstream.patch`,
`patch -p2 < experiments.patch`, `patch -p2 < regex.patch` and `patch -p2 < taylor.patch` in this directory.
