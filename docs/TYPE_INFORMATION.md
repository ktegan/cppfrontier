# Limits without type information

cppfrontier does not type-check Cpp1. It knows the declared types of names
declared in Cpp2 in this translation unit, the passing styles of functions
declared here, and the type IR that metafunctions see. It does not know the
type of an arbitrary expression, the members of a type from a Cpp1 header,
overload sets, argument-dependent lookup, base-class members, or whether a
Cpp1 name is a type, a template, a concept or a value. Of the standard
library it knows the class names of strings, containers, smart pointers,
`std::function` and `std::any`: such a class owns what it holds, is not
trivially copyable, so `in` passes it by reference, and `std::string(...)`
constructs one.

Where a rule depends on a type, the translator does one of three things:

- **Asks the Cpp1 compiler** through a `static_assert`, a constrained helper,
  an `if constexpr (requires ...)` guard or a macro that dispatches on
  `CPP2_TYPEOF`. The rule is exact, and its error comes from the Cpp1 compile.
- **Applies the rule only where the type is visible.** It applies to names
  declared here with a written or simply deduced type, and other operands are
  left to Cpp1 or unchecked.
- **Uses a syntactic rule** that is the same for every type, even where a
  type would allow a better result.

This document lists the features, checks and decisions shaped by that
constraint. It gives each rule and what it costs; [LANGUAGE.md](LANGUAGE.md)
states the rules in full.

## Included `.h2` headers

The translator reads only its input file, which is what "this translation
unit" and "declared here" mean below: the Cpp2 declarations of an included
`.h2` header are known no better than Cpp1 ones. For what a header declares:

- `v = ()` and `v = (a, b)` to `v` of a header's type are `v = {}` and
  `v = {a, b}`, which a converting assignment takes (`()` as `0` for one from
  `int`) and an explicit constructor rejects, where for a type of the file
  that has no `operator=` or one that takes `that` they are `v = T{}` and
  `v = T{a, b}` ([LANGUAGE.md](LANGUAGE.md) "Constructors are `explicit`").
- A last use passed to an `inout` parameter of a header's function is moved,
  which Cpp1 rejects, rather than reported as `inout-last-use`.
- A last use of an object of a header's type is `CPP2_FORWARD(x)`.
- An overload of a header's function `f` with named return values, in the
  same namespace, returns an `f_ret` too, which is ambiguous with the
  header's and does not compile; numbering it `f_ret_2` needs the header's
  overloads.
- Experiments: a header's `lazy` objects are not read through `.value()`, so
  a use of one does not compile; an `inspect` of a header's `@sealed` or
  `@adt` type needs `is _`; `try-operator` does not see through a
  header's alias of `std::expected`; and `@impl` of a header's `@trait` is
  checked only by its concept's `static_assert`, and a `@given` of one is not
  checked against the trait's functions.

## Moves and last use

- **Move or forward.** A definite last use is `cpp2::move(x)` only when the
  declared type of the local or `copy`/`move` parameter is visibly an object
  type. That means a fundamental type, a pointer, or a type this translation
  unit declares (or an alias of one). Any other type may be a Cpp1 reference
  (`std::vector<T>::reference`, `cpp1_ref<T>`, a template parameter, a
  member of a specialization, an alias from a header), so its last use is
  `CPP2_FORWARD(x)`. This still moves an rvalue. Cost: library types such as
  `std::string` read as `CPP2_FORWARD(s)` in the output.
- **Callee parameters are not known.** A last-use argument is moved whatever
  the parameter is. A last use passed to a non-const lvalue reference
  parameter (`std::exchange(x, 0)`, an `inout` parameter of a function
  expression called through a `std::function`) does not compile; one moved
  into an `inout` parameter of a function or constructor declared here is
  `inout-last-use`, as is one forwarded there, other than a `forward`
  parameter that is not a statement parameter constructed from a
  parenthesized list, whose type is not visibly a reference, a type parameter, a
  member type of a specialization or a specialization of a template neither
  declared here nor a standard class template; the
  candidates are those viable for the argument count, where a last argument
  `xs...` passes any number, so a type with a copy
  constructor hides an `inout` converting constructor's last use. An
  argument of a Cpp1 type may convert to the constructed type and be
  copied, so its last use passed to such a constructor is moved and Cpp1
  rejects the binding. A later mention (`_ = x;`) is
  the workaround. The `move-only-to-known-callees`
  experiment moves only into callees known to take the argument by value or
  rvalue reference. Those are functions of this program, so it copies into
  library calls instead.
- **Member copies.** The `member-copied-not-moved` warning (`p.m` copied out
  of a `move` parameter) is limited to a whole initializer, an `=` source or
  a returned value, since a callee may not copy, so `p.a + p.b` is not
  reported. A member known to have a fundamental, pointer or lvalue reference
  type, which a move copies too, is not reported; a member of unknown type
  is, though it may be cheap to copy.
- **`typeid`** always counts as a use, since its operand is evaluated when
  it is a polymorphic glvalue.
- **Evaluation order.** A name mentioned twice in one statement, a capture
  `x$` beside another mention of `x`, and a fold or pack expansion are not
  moved. Which operand is read after a move depends on types (`m[k] = k`,
  `T{s, s}` into `T(std::string const&, std::string)`).
- **Contracts** never move, so a move-only by-value argument in an assertion
  does not compile.
- **Deduced returns.** In a function whose return type is deduced by
  `decltype`, a returned name is not moved, since `cpp2::move(x)` would
  return a reference.

## Initialization

- **Deferred references.** `uninitialized-reference` applies only to a type
  that is visibly a reference (`cpp1_ref<T>`, `cpp1_rvalue_ref<T>` or an
  alias declared here). A Cpp1 alias of a reference gets the Cpp1 error.
- **One initializer.** A typed `x: T = v` is `T x = cpp2::impl::braced<T>(v);`,
  which copies a `v` of type `T` instead of making it the one element of an
  `std::initializer_list`, only where `T` may visibly have an
  initializer_list constructor: a specialization such as `std::vector<U>`,
  a type declared here that declares one, a type template parameter, a
  `decltype` type, or an alias of one. Elsewhere it is `T x {v};`, so a Cpp1
  class not spelled with template arguments, such as a `J` with
  `J(std::initializer_list<J>)`, makes `v` its one element; `x := v` copies
  it. An assignment `w = (v)` to any target is
  `cpp2::impl::assign_one(w, v)`, which tests the types in Cpp1 and copies a
  `v` of `w`'s type.
- **First assignment of a deferred local.** The construction form is chosen
  by syntax: a braced list is `construct_from` a lambda that returns
  `std::type_identity_t<T>{...}`,
  a value of a `T` spelled as an arithmetic type (a fundamental type, or a
  Cpp2, `<cstdint>` or `<cstddef>` alias) is
  `construct(std::type_identity_t<T>{value})`, and anything else is
  `.construct(value)`. Narrowing and aggregate checks come
  from the Cpp1 compiler.
- **Calls that do not return.** A call ends a path only for a fixed list of
  functions and a function a Cpp1 line of the file declares `[[noreturn]]`
  (LANGUAGE.md, "Every path returns a value"); the attribute of a function
  declared in a header is not visible, so a call of one joins the
  following path. `let-else` counts only `return`, `throw`, `break`,
  `continue` and the fixed list as leaving the block.
- **Returning on every path** is checked without the result type: only a
  function whose result type is written and whose body returns a value
  somewhere, so an alias of `void` or `std::void_t<T>` with an empty body is
  not checked.
- **Default constructibility** of a type (#1071) is not diagnosed.
- **List assignments.** `v = ()` and `v = (a, b)` are `v = T{}` and
  `v = T{a, b}` only for a `v` declared with its type `T`; to a deduced
  local, `d := Box<int>(5);`, they are `d = {}` and `d = {a, b}`, which a
  converting assignment takes (`()` as `0` for one from `int`).

## Safety checks

- **Mixed-sign comparisons.** Every `<`, `<=`, `>`, `>=` lowers to
  `cpp2::impl::cmp_*`, whose `static_assert` rejects mixed-sign operands in
  the Cpp1 compile. The translator reports `mixed-sign-comparison` itself
  only when both operands are known integers. That means a decimal or
  `u`-suffixed literal, or an operand whose type is known, as for
  `use-after-move` below (a name or member written with or deduced
  from a value of known type, `x as T`, or a call of a function declared
  here with a written return type), that is a fundamental integer type or a
  type alias declared here for one. `v.size() >= 3` and a capture `x$` fail only
  in the Cpp1 compile. `char` has no
  known signedness, and hex, octal and binary literals may be unsigned.
- **Pointer and string literal comparisons.** `pointer-string-comparison`
  is reported when one operand of a comparison, `is` test or inspect pattern
  is a string literal and the other's type is known to be a pointer.
- **Division by zero.** Every `/` and `%` denominator is
  `CPP2_ASSERT_NOT_ZERO(CPP2_TYPEOF(numerator), denominator)` (`_LITERAL`
  for a decimal literal), which checks
  only integral operands when the Cpp1 is compiled. The numerator is
  everything before the operator, so `x / i / 0` with a `double x` is not
  checked.
- **Pointers.** Null initialization and assignment, and pointer arithmetic,
  are checked for names declared `*T`, or with a type alias declared here
  that names one, `P` or `Q<int>` for `P: type == *int` or `Q: <T> type == *T`
  (not `decltype(q)`), or deduced (`q := v`, `q: _ = v`, `q: const _ = v` or
  a function's result type `-> _` from its first returned value) from a `v`
  that is a pointer-valued name, qualified or not, call or member `s.p` or
  `this.p`, possibly dereferenced, or any postfix expression ending in `&`,
  as `this&` or `v[0]&`, also in grouping parentheses, or a value whose type
  is written: a typed value `:*T = x&`, `unchecked_cast<*T>(v)`, `v as *T`
  for a postfix expression `v`, or `inspect v -> *T { ... }`; arithmetic on
  such a value itself, `(:*T = x&) + 1` or `unchecked_cast<*T>(v)[0]`, is
  checked too. Names are found by scope lookup,
  and for `*T` data members, and calls of a member function that returns
  one and has no overloads, reached through `this` or an object of a type
  declared here, found by scope lookup (`A::S`, `const S`, `T<int>` and an
  alias of one name `S` and `T`, unless a Cpp1 line holds `T`'s name),
  each also in grouping parentheses or dereferenced to a
  pointer (`pp*` for `pp: **int`), and for calls of a function without
  overloads that returns a pointer, since overload resolution is not
  followed: not of one whose name a Cpp1 line holds, or to whose overload
  set a using-directive of a namespace not declared here may add one. A call through a function pointer gives the function's
  result type. A `+` or `-` whose other operand is a name of a named type,
  declared or deduced as above (`u := :std::string = "x"`), that is not a
  `<cstdint>` integer, such as `std::string`, is an
  operator call, so `p + i` for an `i` of an integer alias declared elsewhere
  is not checked. A pointer after `+` is checked only after an integer
  literal or a name visibly not of class type: a generic parameter or a local
  deduced from anything but an integer literal or a value of written type
  may be a `std::string`, so
  `s + p` is not checked. A pointer from a Cpp1 call or a member of a Cpp1 type is
  not checked.
- **Null dereference.** `p*` stays a run-time `assert_not_null`, since writes
  from Cpp1 code, containers and smart pointers cannot be followed.
- **`type-as-operand`** recognizes only fundamental type names.

## Calls and lookup

- **UFCS.** `x.f(args)` lowers to `CPP2_UFCS(f)(x)(args)`, so the Cpp1
  compiler chooses the member or the free function. In a type's `decltype`,
  a template's `requires` clause, a call named after the object it
  initializes or, in a function expression, after a local of an enclosing
  function, and calls in metafunction-generated members, the call is a
  member call. A support name, a fundamental alias and `unique.new<T>()` are
  called as elsewhere there, and so is a qualified call `x.N::f()`, except
  in a type's `decltype`, which is rendered without lookup, where it is the
  member call `x.N::f()`. `inout-last-use` and the exclusivity check do not report
  `x.f()` for `x` of a type other than a fundamental or pointer type or one
  declared here with bases declared here, or an alias of one, which may have
  a member `f` they cannot see, nor one whose `f` is a data member, such as
  a `std::function`, which may call any function, nor a call of a namespace function whose name a Cpp1 line or
  directive holds, which may declare another overload.
- **Qualified UFCS.** `x.N::f(args)` is the free call `N::f(x, args)`,
  unless `N::f` is a function with a `this` parameter of a type declared
  here, or `N` is a base of the enclosing type whose `f` is not declared
  here (overloads with and without
  `this` give `CPP2_UFCS(N::f)`, which tries both). Another type from Cpp1 code
  gets the free call. GCC and Clang each
  reject one of the two spellings before choosing, so both cannot be
  emitted.
- **Lookup** finds the first declaration in the innermost scope that has one,
  as Cpp1 does: a type's scope includes its bases declared here, directly or
  through an alias, their template arguments ignored, and of a base with
  template arguments in a template only the data members and functions, which
  are reached through `this->`; an unqualified name in a type with a base
  of Cpp1 code, which may declare it, also a type, finds nothing known; a
  namespace that a Cpp2 using-directive names
  is searched where Cpp1 searches it, its functions joining the overload set
  of the namespace where its names are visible, as a using-declaration's join
  its scope's, and the name before `::` finds only a namespace or a type,
  through an alias of one (of a specialization, `B: type == B_t<int>`, the
  template's members). `x.m` resolves only through `this` or an object whose
  declared type names a Cpp2 type or an alias of one, other than a
  specialization of a template whose name a Cpp1 line holds, which may
  specialize it with other members (`template<> class B<int>`). For a call's
  candidates, argument-dependent lookup searches the namespace of an
  argument of a type declared here without bases or template arguments,
  for a standard type `std::T<args>` those of its template arguments, as
  `std` holds no function of this program, and every namespace for an
  argument of another type that is not fundamental,
  unless ordinary lookup finds no function here. In a member function of a
  type with a base neither declared here nor dependent, which Cpp1 lookup
  searches, an unqualified name found outside the type may name a member of
  that base, so its type and its callees are unknown, as are the callees of
  an unqualified call whose overload set a using-declaration of a name not
  declared here or a using-directive of a namespace not declared here may
  add functions of Cpp1 code to. Overloads, other ADL, members
  of other bases and Cpp1 declarations, a Cpp1 `using namespace` line
  included, are not modeled.
- **Named arguments and by-name parameters** are not provided. They need the
  callee's signature and would stop working for overloaded or Cpp1
  functions.
- **Standard headers** are inferred from a fixed table of library names.

## Parameters, returns and templates

- **Typed `in`.** A type is `cpp2::impl::in<T>`, which chooses by-value or
  `const&` in Cpp1, unless it names a template parameter of the function,
  which `in<T>` would make non-deducible, or for a constructor of its class,
  so class template argument deduction sees it: then it is `T const&`, and a
  deduced one is `auto const&`. No copy-cost analysis is made; `in_ref` asks
  for a reference.
- **`typename`** is added to a qualified name whose first component is an
  enclosing template type parameter or a nested type of an enclosing
  template, with or without template arguments, or whose scope has template arguments
  naming one. A member of a dependent base, or a name dependent only through
  a Cpp1 alias, needs `type T::member`.
- **Members of a dependent base** are found by their name in a base declared
  in this translation unit; one of a Cpp1 base or of a template parameter
  base, such as `size()` with `this: std::vector<T>`, needs `this.size()`.
- **Typed `forward` parameters and typed packs** emit a
  `std::is_convertible_v` constraint. A pack whose type expands a template
  parameter pack, of the function or, outside `forward` and assignments, of
  an enclosing class, is a Cpp1 pack expansion instead, `Ts const& ...xs`
  (an `in` pack of an enclosing class's pack in a member function other than
  a constructor is `cpp2::impl::in<Ts> ...xs`, as a single `in` parameter
  is). A deduced `move` parameter is `cpp2::not_lvalue_reference auto&& x`,
  or gets `requires (cpp2::not_lvalue_reference<T>)` for a template or
  invented type `T` (`<decltype(xs)>` for a typed pack). A deduced default
  is a defaulted template argument `std::remove_cvref_t<decltype(value)>`,
  below one `std::remove_cv_t<std::remove_pointer_t<...>>` for each `*` in
  `*_`.
- **Constrained parameters** are `C auto` for `in`, `copy` and `inout`, so
  Cpp1 orders overloads by subsumption; a `move` or `forward` one, since
  `C auto&&` would check `C<T&>`, and one with an operator constraint take an
  invented template parameter that the `requires` clause constrains.
- **Forwarding returns.** What a return refers into is found syntactically:
  its leading name, followed through member accesses, subscripts, calls,
  postfix operators, `as` casts and `move` and `forward`, up to a postfix `*`. `-> forward T` and
  `-> forward_ref _` reject returns into locals and `copy`/`move`/`in`
  parameters. `return s[0];` for a local `std::span` is rejected though the
  element outlives the function, and a pointer to a local reached through
  `p*` is accepted, as is a deduced statement or range parameter bound to a
  temporary, `(e := x + 1)` or `for make() do (e)`, which is taken to refer
  into what its initializer or range names. A local reference bound through
  a pointer, `r: cpp1_ref<int> = p*;`, names nothing, so returning it is
  rejected. `-> forward _` and expression bodies emit
  `static_assert(!std::is_reference_v<decltype(expr)>)` for a return into a
  local or a `copy` or `move` parameter, so the Cpp1 compiler decides. A
  returned address `x&` is checked by the same rules as a `-> forward T`
  return, whatever the return type.
- **Comparison return types** are checked by spelling: `==` to `>=` return
  `bool`, and `<=>` returns a `std::` ordering category spelled as such, or
  deduces.
- **Concepts.** For a concept declared here, the translator checks that it
  is a concept, that its first parameter is a type and the argument count.
  Satisfaction, and constraints naming Cpp1 concepts, are left to Cpp1.
- **Checks left to the Cpp1 compiler.** A default followed by a parameter
  without one, a template `main`, a `requires` clause on a non-template
  function, a shadowed template parameter, a fold or `sizeof...` over a
  non-pack and an unexpanded pack are reported clearly by Cpp1.
- **Fixed-width aliases.** `i64` and `u64` are `std::int64_t` and
  `std::uint64_t`, whose fundamental types differ between platforms. A
  qualified `my::u16` is not an alias.

## Function expressions

- **`mutable` when a capture may change.** A call of a capture or of a
  member function on it (`rng$()`, `v$.size()`) cannot be told const from
  non-const without the capture's type, so it counts as a change. So does
  passing it to a call unless every candidate is a Cpp2 function of this
  translation unit, which no Cpp1 code may overload, taking it `in` or
  `copy` (`std::size(v$)` counts), initializing from it an object of a
  type that may refer to it (any but a deduced, fundamental or pointer type
  or a callee's type parameter: `std::string` counts, as `std::span<int>`
  must) or assigning it to an object known to have one, and every other use the rule in
  LANGUAGE.md ("A function expression is `mutable` only when ...") does not
  know to be a read; the function expression is then `mutable`.
- **Calls through a function expression** see its parameters when it is
  called where it appears or through an object of a deduced type that it
  initializes, `f := :(inout t: T) = ...`. Through any other object, as
  `f: std::function<void(T&)> = ...` or a copy `g := f;`, a last-use argument
  to its `inout` parameter is moved (see "Callee parameters are not known").

## `is`, `as` and `inspect`

- **Type subjects.** `T is X` is a compile-time query only when `T` is
  visibly a type: a template type parameter, a fundamental type, or a type
  declared here (or an alias of one). Any other subject is a value, so
  `std::string is X` asks about a value.
- **Concepts after `is`.** `x is C` is `C<CPP2_TYPEOF(x)>` only for a concept
  declared here. A Cpp1 concept such as `std::integral` is read as a type or
  template and does not compile there; constrain a parameter instead.
- **Value or type after `is`** is syntactic: a parenthesized operand, a
  literal, a function expression, or one starting with `-`, `+` or `!` is a
  value, and anything else is a type-id, so a variable is written `x is (y)`.
- **Alternatives.** Each `inspect` alternative is guarded by
  `if constexpr`, which tests that its pattern can match a subject of the
  subject's type (its `is` test is not statically `std::false_type`), so a
  generic `inspect` leaves out the alternatives whose patterns cannot
  apply, with their guards and values. An alternative whose pattern can
  apply and whose value does not initialize the result type as `:T = value`
  does is a compile error, a `static_assert` where the value holds no
  capturing function expression or for-comprehension (LANGUAGE.md,
  "`inspect` result type").

## Metafunctions

- **`@union`** with a move-only alternative keeps its copy members, since
  constraining them on copyability would work only in template unions.
- **Postfix `++`/`--`** counterparts are generated unless reflection sees a
  deleted copy constructor on a type declared here.
- **`@enum` values** must fit the underlying type, computed from literals.
- **Generated assignments.** A written assignment from a converting
  constructor's type is found by the Cpp1 spelling of the type, so
  `x: ::std::string` and `x: std::string` differ, and `that` is required for
  a parameter spelled with the type's own name, not for `Outer::X` or an
  alias of it; each such pair is left to the Cpp1 compiler's redeclaration
  error.
- **Members a generated assignment sets.** `generated-assignment-member`
  reports a member whose type is spelled `const T`, `cpp1_ref<T>` or
  `cpp1_rvalue_ref<T>`, or names an alias declared here of one; through a
  Cpp1 alias or a type template parameter the member gets the Cpp1 error,
  or for a reference is assigned through. A member set from a one-value default
  `m: M = (x)` is assigned `x` or `M{x}` as `std::is_assignable_v` decides
  in the Cpp1 compile (`cpp2::impl::assign_braced`).

## Declaration order

- **Hoisting and definition order** follow the names that signatures,
  defaults and `requires` clauses mention, and words in Cpp1 lines. A
  function whose signature names, by the first part of a name, a word of
  a Cpp1 line or directive before it (after the leading lines), or that
  follows an `#include` or import there and names anything not declared in
  Cpp2, is kept in source order, since that line may declare it; so is a
  type whose template head, `requires` clause or template parameter
  defaults name such a word, and a concept that names one or such a
  concept. A Cpp1 keyword, such as `sizeof`, never counts, and `std`
  counts only after an `#include` or import. A name that a
  macro declares without spelling it, or a Cpp1 declaration in a Cpp2
  namespace, is not seen.
- **Type definitions** are ordered by bases and data members held whole, not
  through a pointer or a template argument other than one of a standard
  holder or of a type template of the program that holds that parameter
  whole, found by the template's name; a nested type that holds its
  enclosing type so is defined after it.
- **Deduced return types.** A definition waits for a later function with a
  deduced return type that it may call, found by the function's name in its
  text, unless lookup finds each use of the name in its source to be a
  local, parameter or data member, and by an operator's token in its
  source: `-` in `n - 1` but not in `->`, `[` for `[]`, a `(` after an
  operand for `()`, `!=` also for `==`, and each relation also for `<=>`.
  Only definitions move: a default argument, a data member's initializer or
  a `decltype` that calls a later deduced function stays an error. Moving that
  function's definition ahead would rely on the same name matching, and a
  member `size` and a free `size` would look alike, so it could reorder code
  that compiles today.
- **Constants defined after the types.** A constant or constexpr function
  names a definition emitted after the types by what lookup finds for each
  name, else by the name, a constructor by its type's name and an operator
  by its token, as above, but for the `==` that declares it. A name after
  `x.` is a member when `x` is `this`, or a data member, parameter or local
  declared with a type of this translation unit that has a member of that
  name (`inner.size()`, `b.inner.size()`), else it is matched by name.
- **Moving a constant or a type ahead** of an earlier use follows the names
  in their Cpp1 text. A constant's own name there, and the name of a
  type's own member (not a nested type's) in the type, name that declaration or member unless qualified other
  than by a type, as `::k` or `n::k` and not `t::k`, so a constant `k` and a
  member `t::k` do not pull a same-named constant in another namespace.
- **Namespace-scope objects** need a declared type unless they are `==`
  constants, since a deduced type cannot be declared before its definition.

## Parsing without lookup

- **`<`.** `>=` and `>>=` after `<` are operators, since a template cannot
  be told from a comparison.
- **`*` and `&` in template arguments.** `std::vector<Foo*>` is
  `postfix-star-in-template-argument`, since `Foo` may be a type or a value.
  `|` and `&` in a template argument are Cpp1 operators unless the argument
  is marked `type`. An argument spelled with a leading `*`, `const` or `type`
  is a type.
- **`sizeof`, `alignof` and `typeid`** take a Cpp2 type-id only when the
  argument begins with `*` or `const`.
- **Binary folds.** Which operand of `(init op ... op pack)` is the pack is
  not checked.
- **Cpp2 nested in a Cpp1 body** is left to the Cpp1 compiler, since it
  cannot be told from a label.

## Experiments

The opt-in experiments ([EXPERIMENTS.md](EXPERIMENTS.md)) rely on what is
known in this translation unit:

- `use-after-move` follows only names whose type is known not to be a
  scalar. That means written, or deduced from a literal without a
  user-defined suffix (`"ab"s` and `5_km` may be of any type), `:T = v`, `x as T`,
  a constructor of a type declared here, a call of a function declared here
  with a written return type that its overloads viable for the call share,
  or a name or member of known type. A call of a namespace function is not
  known when a Cpp1 line holds its name, which may declare another
  overload, or a using-declaration or using-directive of Cpp1 code's names
  may add one (also a Cpp1 line's `using namespace std;`, which applies to
  the whole file), nor when it is unqualified and an argument's type may be of
  another namespace, whose functions of Cpp1 code argument-dependent lookup
  may find, as `std::distance` for iterators. Range-for and destructuring know only standard containers, `std::pair` and
  `std::tuple`. `n := args.ssize()` is not followed, and
  `std::getline(in, line)` counts as a read.
- `linear`, `exclusivity` and `move-only-to-known-callees` see the passing
  styles of functions declared here and skip calls they cannot resolve,
  including UFCS calls on library types. Overloads must agree.
- `checked-arithmetic` checks operators over known integers. Calls, `t.v`,
  range-for variables, deduced parameters and floats stay plain, and so does
  the rest of a chain after the first unknown operand.
- `sealed` and `patterns` check exhaustiveness only for a subject declared
  with a sealed, `@adt` or `@enum` type (or `p*` of one), so a smart pointer
  subject needs `is _`.
- `newtype`, `delegate`, `given` and `try-operator` match declared types by
  spelling. `delegate` forwards only members of a non-template type declared
  here. `try-operator` leaves the failure conversion to Cpp1.
- `trait` checks satisfaction and the archetype with Cpp1 `static_assert`s.
- `condition-bindings`: a binding is `auto&&`, so `use-after-move` and
  `linear` do not track moves out of it.
