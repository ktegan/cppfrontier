# Where types come from

A type reaches a rule from one of three places.

- **Clang.** Without `-translate-only`, the translator compiles its Cpp1
  with an in-process Clang, and the binder maps Clang's declarations, types
  and resolved callees back to Cpp2 source (`src/facts.hpp`). The typed
  checks (`src/check/`, [Safety checks](#safety-checks)) read those facts in
  each instantiation, and Clang's own errors are reported at the Cpp2
  tokens. Clang's decision round (decisions 43, 46 and 48) lowers a
  translation again where a last-use move makes a call ill-formed or a
  function expression emitted without `mutable` changes a capture, until a
  parse makes no new decision, for at most five parses (`max_rounds`); the
  fifth is lowered with every last use unmoved and every such function
  expression `mutable`, with the warning `decision-round-bound`.
  With `-translate-only` there is no Clang: no facts, no typed checks, no
  decision round (lowering keeps unmoved only a last use that a callee it
  knows takes by non-const lvalue reference, and makes `mutable` every
  function expression whose body may change a capture), and the typed
  checks' errors are left to what the Cpp1 compiler reports. The checks that read the
  translator's own model run in both modes.
- **The translator's own model.** Lowering runs before Clang, in both modes,
  so what it decides from types it reads from the program: the declared
  types of names declared in Cpp2 in this translation unit (`this` and `that`
  are of the type whose member function declares them), the passing styles
  and return types of its functions, the type IR that metafunctions see, the
  names Cpp1 lines declare, read at word level (`cpp1_model`: functions,
  classes, aliases and alias templates, the parameters a function may
  write through, `[[noreturn]]`), and, by the spelling of a written type,
  which standard classes own what they hold (strings, containers, smart
  pointers, `std::function`, `std::any`) and which are views, locks or
  immovable (`known_types`). It knows no result type of a standard or Cpp1
  function or member, no element type of a standard container, range or
  destructured object, and no type of a Cpp1 class's members: a rule that
  depends on one is written into the generated Cpp1, for Clang's facts or
  the Cpp1 compiler to decide.
- **The Cpp1 compiler at compile time.** A `static_assert`, a constrained
  helper, an `if constexpr (requires ...)` guard, a macro that dispatches on
  `CPP2_TYPEOF`, or a runtime trait such as `cpp2::impl::owner<T>` decides
  the rule exactly for every type, and its error comes from the Cpp1
  compile.

Where lowering's model does not know a type, a rule is left to the Cpp1
compiler, applied only where the type is visible, or made syntactic, the
same for every type even where a type would allow a better result. The
diagnostics the translator reports before Clang read the same model. This
document lists the features, checks and decisions that depend on where
their types come from, and what each costs; [LANGUAGE.md](LANGUAGE.md)
states the rules in full.

## Included `.h2` headers

The declarations of an included `.h2` header are declarations of this
translation unit ([LANGUAGE.md](LANGUAGE.md) "Included `.h2` headers"), so
"declared here" below includes them. The translator reads them without
their function bodies' statements, before the file's metafunctions run, so
an `@impl` or `@given` of a header's `@trait` is checked as one of the
file's own. Clang's facts cover a header's code too: the typed checks run
on each header's program in the translation that includes it, and report
in the header. A typed check of the file reads a header's Cpp2 type as a
Cpp2 type, as `dangling-view` a constructor's parameters,
`inspect-exhaustiveness` a sum type's cases and `linear` a `@linear` type, and a header's function or
constant as one of the file's: `dangling-view` follows a call into it,
`exclusivity` checks a call of it, the pointer a call of it returns is no
Cpp1 function's to offset (`pointer-arithmetic`), and `narrowing-assignment`
reads its parameters' types and `mixed-sign-comparison` a constant declared
with `==`.

## Moves and last use

- **Move or forward.** A definite last use is `cpp2::move(x)` only when the
  declared type of the local or `copy`/`move` parameter is visibly an object
  type. That means a fundamental type, a pointer, or a type this translation
  unit declares (or an alias of one). Any other type may be a Cpp1 reference
  (`std::vector<T>::reference`, `cpp1_ref<T>`, a template parameter, a
  member of a specialization), so its last use is
  `CPP2_FORWARD(x)`. This still moves an rvalue. Cost: library types such as
  `std::string` read as `CPP2_FORWARD(s)` in the output.
- **Callee parameters come from Clang.** A last-use argument is moved
  unless moving it makes its call ill-formed and the call binds it to an
  lvalue reference without the move, which Clang's decision round finds
  (decision 43; [LANGUAGE.md](LANGUAGE.md) "Reference parameters"). Cost:
  a translation with such a call, or with a function expression that
  must be `mutable` (see Function expressions), is lowered and parsed
  again, which 20 of the 1,338 ports that compile are, two of them
  (`capture_nested_mutable`, `capture_mutable_bound`) more than twice
  (`tools/decision-rounds.sh`). With `-translate-only` the parameter must be known to be a
  non-const lvalue reference: one of a function that Cpp1 lines declare,
  also a member function of a Cpp1 class called on an object of that class,
  or of a listed standard function or member, as `std::exchange(x, 0)`,
  `a.compare_exchange_strong(e, d)` or a distribution's `d(gen)` ([LANGUAGE.md](LANGUAGE.md)
  "Reference parameters"); a last use passed to such a parameter of a
  callee the translator does not see (a function of a Cpp1 header, an
  `inout` parameter of a function expression called through a
  `std::function`) does not compile there. One moved
  into an `inout` parameter of a function or constructor declared here is
  `inout-last-use`, as is one forwarded there (a destructured name whose
  element type is not known is `cpp2::impl::inout_element<decltype(x)>(x)`
  there, a static assertion unless it is a reference), other than a `forward`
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
  the workaround.
- **Member copies.** The `member-copied-not-moved` warning (`p.m` copied out
  of a `move` parameter) is limited to a whole initializer, an `=` source or
  a returned value, since a callee may not copy, so `p.a + p.b` is not
  reported. A member known to have a fundamental, pointer or lvalue reference
  type, which a move copies too, is not reported; a member of unknown type
  is, though it may be cheap to copy.
- **Holders.** Whether a value refers to the objects it is made from is
  read from known types: a holder type is a standard view (also a range
  view such as `std::generator` or `std::ranges::subrange`), a type of this
  program (also of an included `.h2` header) with a data member or base that is a
  pointer, a reference or of a holder type, or a template with a pointer
  or a holder type among its arguments; a class that a Cpp1 line declares
  is decided by the runtime trait below. A call of a function of this
  program whose written return type is a pointer, a reference, a holder
  type or a `decltype`, which may be one, refers into its arguments, and
  so does a call of unknown result type (a function or member of Cpp1 code
  or the standard library, a `std::function` object) and a call of a macro
  the file defines, whose local's type the trait below decides by. A local
  of unknown type made by a call, or named whole where a part or another
  local takes it, may be a `std::unique_ptr` or `std::shared_ptr` that
  takes over its object: `cpp2::impl::taken_over<decltype(p)>` among the
  holders is an owner when it is one. A member of unknown type, `c.w` of a
  Cpp1 class, may observe, so a smart pointer assigned to it is decided by
  the object's type. A function a Cpp1 line
  declares may write through each parameter whose type is a non-const
  lvalue reference, as through an `inout` one; a function of a Cpp1
  header may not be seen to. A type with a pointer member keeps every name its initializer
  mentions unmoved while it is used, which may copy where a move would do.
  The captures of a function expression are followed only for a call of
  the local it initializes, `g(s)`, or of a local initialized by a whole
  such local, `h := g;`: a copy made otherwise (`h = g;`), or a function
  given it, may store its arguments unseen. `std::invoke` and `std::apply`
  call the function named by their first argument, `std::apply(f, std::tie(a, b))`
  as `f(a, b)` for writes, and the bound arguments of `std::bind_front`,
  `std::bind_back` or `std::bind` are the captures of the callable it
  returns, whose function is not followed.
  A function's deduced return `-> _`, or written return type
  `std::function` or another type-erased callable, is a holder when a
  return statement's value, or its expression body, is one by these rules.
  A number argument is taken to be read by value only when it is an
  operand of an operator or each candidate takes it `in` or `copy`; a
  number is a value of known fundamental type (see [Experiments](#experiments)
  for how a type is known) or `@enum` or `@flag_enum` type. Every other
  local made from a name may refer to it, and where the translator does not
  know its type the last use is `cpp2::impl::last_use<decltype(h)>(s)`,
  which the runtime's `cpp2::impl::owner` decides when the Cpp1 compiles
  ([`LANGUAGE.md` "Moves and last use"](LANGUAGE.md#moves-and-last-use)).
  A `move` argument a holder of unknown type keeps is
  `cpp2::impl::last_use_argument<decltype(h)>(s)`, whose static assertion
  is `move-argument-held`; the error names the argument and its holders,
  but not the line of their later use, which only the translator knows.
  An unknown type owns its data there; the `owning-last-use` experiment
  makes it refer, so a move-only one then needs `move x`.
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
  `v` of `w`'s type, or `w = { v }` for a constant `v` and a target not
  declared with a Cpp2 type.
- **First assignment of a deferred local.** The construction form is chosen
  by syntax: a braced list is `construct_from` a lambda that returns
  `std::type_identity_t<T>{...}`, as is a constant,
  a value of a `T` spelled as an arithmetic type (a fundamental type, or a
  Cpp2, `<cstdint>` or `<cstddef>` alias) is
  `construct(std::type_identity_t<T>{value})`, a value of a `T` that may have
  an initializer_list constructor is `construct_from` a lambda that returns
  `cpp2::impl::braced<T>(value)`, and anything else is `.construct(value)`. Narrowing and aggregate checks come
  from the Cpp1 compiler.
- **Calls that do not return.** A call ends a path only for a fixed list of
  functions and a function a Cpp1 line of the file declares `[[noreturn]]`
  (LANGUAGE.md, "Every path returns a value"); the attribute of a function
  declared in a header is not visible, so a call of one joins the
  following path. `let-else` counts the same calls as leaving the block, with
  `return`, `throw`, `break`, `continue` and a `while true` loop that no
  `break` leaves.
- **Returning on every path** is checked without the result type from Clang:
  a function whose result type is written is checked when its body returns a
  value somewhere, or when the type is visibly not `void` (another
  fundamental type, a pointer, a type declared here or `forward T`), so an
  alias of `void` or `std::void_t<T>` with an empty body is not checked.
- **Default constructibility** of a type (#1071) is not diagnosed.
- **List assignments.** `v = ()` is `cpp2::impl::assign_default(v)` and
  `v = (a, b)` is `v = CPP2_TYPEOF(v){a, b}`, for a declared and a deduced
  `v`, so the Cpp1 compiler supplies the type; only a target of a type
  declared here without an assignment from its own type takes `{a, b}` by a
  converting assignment.

## Safety checks

The checks below are typed checks (`src/check/operand_types.cpp`,
`src/check/pointer_checks.cpp`, `src/check/dangling_views.cpp`,
`check_returned_views` in `src/check/dangling.cpp`): they read the type Clang gives each operand,
in each instantiation of a template, so they are exact where Clang binds the
operand and silent where it does not, as in a dependent expression that no
instantiation reaches. They run after Clang's check of the translation, also
when it reports errors, but not with `-translate-only` and not after an error
of the translator's own.

- **Mixed-sign comparisons.** Every `<`, `<=`, `>`, `>=` lowers to
  `cpp2::impl::cmp_*`, whose `static_assert` rejects mixed-sign operands in
  the Cpp1 compile, once for each pair of types. `mixed-sign-comparison` is
  also reported at each comparison, `==`, `!=` and an `is` test or inspect
  pattern with a value included, whose operands are integers of different
  signedness: not `bool`, plain `char` or an unsigned type narrower than
  `int`, not an integer literal without a `-`, and in an equality not a name
  of an `==` constant with such a value. Where both report a comparison, only this error is shown, and
  Clang's own narrowing error or warning at a narrowed literal gives way
  to `narrowing-assignment` the same way. With `-translate-only` only the
  Cpp1 compile's `static_assert` remains.
- **Pointer and string literal comparisons.** `pointer-string-comparison`
  is reported when one operand of a comparison, `is` test or inspect pattern
  is a string literal and the other is a pointer or an array.
- **Literal assignments.** `narrowing-assignment` (LANGUAGE.md) is reported
  for an integer or floating-point literal assigned to, returned as, passed
  as an argument for, or a default argument of, a number type that cannot
  hold it, and for `T(300)` or `(300).T()` of a number type `T`; one that
  initializes an object is Clang's `narrowing-conversion`. It is also
  reported where a floating-point value converts implicitly to an integer
  other than in an initialization, and an integer to a narrower one with
  `-experiment=integer-narrowing`.
- **Temporaries held by views.** `dangling-view` (LANGUAGE.md) is a typed
  check (`src/check/dangling_views.cpp`) that reads, in each
  instantiation, the type and value category Clang gives each expression,
  the function each call resolves to with its `[[clang::lifetimebound]]`
  parameters and object (`callee_info`), and what the binder finds of each
  type: whether it refers (`type_info::refers`) or holds
  (`type_info::holds`), its template arguments and the elements a list
  initializes. A fact that is unknown or dependent ends the search, so the
  check reports less, not more. With `-translate-only` it does not run,
  and only an interpolation (`interpolation-lifetime`) is checked; the
  Cpp1 compiler's `-Wdangling` warnings remain.
- **Returned views.** In a function whose return type is a view type, a
  returned part of an object the function owns or of a temporary, `v[0]`,
  `v.front()`, `o.value()`, `p*` or `vec()[0]`, is `owned-address-return`
  when Clang's type of the part is a standard string or container or a
  `std::array` (`type_info::owner`); the translator's own check reports
  the parts whose type it knows, a member `x.name` of a Cpp2 type. With
  `-translate-only` the others are not reported.
- **Returned addresses of parameters passed by value.** Clang's
  `-Wreturn-stack-address`, a returned address of or reference to a local
  or a parameter, is an `owned-address-return` warning where the
  translator's own rule (LANGUAGE.md, Returned addresses) does not report
  the return (one into a temporary is `dangling-view`'s). With
  `-translate-only` it is the Cpp1 compiler's warning.
- **Division by zero.** Every `/` and `%` denominator is
  `CPP2_ASSERT_NOT_ZERO_OP(CPP2_TYPEOF(numerator), op, denominator)`
  (`_LITERAL_OP` for a decimal literal), which checks
  only integral operands when the Cpp1 is compiled. The numerator is
  everything before the operator, so `x / i / 0` with a `double x` is not
  checked. A divisor that is the literal 0 is `division-by-zero` when the
  division's operands are integers.
- **Shift counts and pure virtual calls.** A shift by an integer literal
  that is negative or not less than the width of the left operand's
  promoted type is `shift-count`, and a call of a pure virtual function on
  `this` in a constructor or destructor is `pure-virtual-call` (LANGUAGE.md,
  Safety checks); each reads the operand's integer type or the callee
  Clang resolves.
- **Pointers.** Null initialization and assignment, arithmetic and `~` are
  checked on every operand whose type is a pointer, and arithmetic also on
  an array or string literal, which decays to one; an operator that calls
  an operator function, as `std::string + p` does, is not checked. Only
  arithmetic on an address `x&`, which needs no type, is reported with
  `-translate-only`.
- **Null dereference.** `p*` stays a run-time `assert_not_null`, since writes
  from Cpp1 code, containers and smart pointers cannot be followed.
- **`type-as-operand`** recognizes only fundamental type names.

## Calls and lookup

- **UFCS.** `x.f(args)` lowers to `CPP2_UFCS(f)(x)(args)`, so the Cpp1
  compiler chooses the member or the free function, also through a UFCS
  function object outside function bodies. A call in a type's `decltype`
  or a template's `requires` clause that calls no function object
  (`x.f<T>()`), a call named after the object it
  initializes or, in a function expression, after a local of an enclosing
  function, and calls in metafunction-generated members, are member calls. A support name, a fundamental alias and `unique.new<T>()` are
  called as elsewhere there, and so is a qualified call `x.N::f()`, except
  in a type's `decltype`, which is rendered without lookup, where it is the
  member call `x.N::f()`. A receiver's declared type, for the free call
  of a fundamental receiver and the fallback of a member-hidden function,
  is that of the object or parameter it names, also through parentheses, a
  capture `o$`, a dereference `p*`, the type `p` points to, and a data
  member `a.m`, `this.m` or `that.m` of a type declared here; for one
  without a declared type, a deduced local such as `p := o`, the type known
  as under Experiments below. A receiver of unknown type, a range-for
  parameter or an element `a[i]`, falls back to the one namespace of the
  program that declares a function of the name, if only one does.
  `inout-last-use` does not report
  `x.f()` for `x` of a type other than a fundamental or pointer type or one
  declared here with bases declared here, or an alias of one, which may have
  a member `f` they cannot see, nor one whose `f` is a data member, such as
  a `std::function`, which may call any function, nor a call of a namespace function whose name a Cpp1 line or
  directive holds, which may declare another overload.
- **Qualified UFCS.** `x.N::f(args)` is the free call `N::f(x, args)`,
  unless `N::f` is a function with a `this` parameter of a type declared
  here, or `N` is a base of the enclosing type or a class whose `f` is not
  declared here, a standard string, container, smart pointer, path or view among
  them (overloads with and without
  `this` give `CPP2_UFCS(N::f)`, which tries both). Another type from Cpp1 code
  gets `CPP2_UFCS(N::f)` where `N` names the declared type of `x`, else the
  free call. GCC and Clang each
  reject one of the two spellings before choosing, so both cannot be
  emitted.
- **Lookup** finds the first declaration in the innermost scope that has one,
  as Cpp1 does: a type's scope includes its bases declared here, directly or
  through an alias, their template arguments ignored, and of a base with
  template arguments in a template only the data members and functions, which
  are reached through `this->`; an unqualified name in a type with a base
  of Cpp1 code, which may declare it, also a type, finds nothing known, as
  does a name that Cpp1 namespace braces declare in a namespace that lookup
  reaches before it finds the name, `namespace N { int f(int); }` for `f`
  in a Cpp2 `N` that does not declare it, which hides an outer Cpp2 `f`,
  or names of a Cpp1 namespace that a Cpp1 using-directive in such braces
  names, as if declared in `N` (Cpp1 makes them visible from `N` as
  declared in the nearest namespace that encloses both), or a name whose
  declarations in a namespace differ in kind across the branches of one
  `#if` group; a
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
- **Bit-fields.** Which Cpp1 members are bit-fields is not known. The
  runtime functions behind `as`, `is`, a mixed-sign comparison, a checked
  subscript and a formatted interpolation take their operands as `auto&&`,
  and a non-const reference cannot bind a bit-field, so `x.a as i64`,
  `x.b < n`, `v[x.a]` and `(x.b:>3)$` on a bit-field of a modifiable `x`
  do not compile, as upstream. Through a `const` object, such as an `in`
  parameter, they compile. Copy the member first, `a: int = x.a;`.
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
  `std::is_convertible_v` constraint. The checks read such a parameter as
  of the type it is declared with, though each argument keeps its own type:
  `xs < n` for `xs...: unsigned` and an `int` `n` is a mixed signed/unsigned
  comparison even when the arguments are `int`s. A pack whose type expands a template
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
  `p*` is accepted when the pointer was assigned after its declaration, as is a deduced statement or range parameter bound to a
  temporary, `(e := f(x))` or `for make() do (e)`, which is taken to refer
  into what its initializer or range names. `-> forward _` and expression bodies emit
  `static_assert(!std::is_reference_v<decltype(expr)>)` for a return into a
  local or a `copy` or `move` parameter, so the Cpp1 compiler decides. A
  returned address `x&` is checked by the same rules as a `-> forward T`
  return, whatever the return type. Two rules use known types: an iterator
  or pointer `c.begin()`, `c.find(k)`, `c.data()`, `c.c_str()` or `p.get()` points into `c` only
  where `c` is known to be of a standard string or container type, and a
  returned view (a result of a view type) of a name views a local only
  where the name is known to be of such a type, or, after Clang's parse,
  where Clang's type of it or of a part of it is one (see Safety checks);
  another name is followed through its initializer instead.
- **Comparison return types** are checked by spelling: `==` to `>=` return
  `bool`, and `<=>` returns a `std::` ordering category spelled as such, or
  deduces.
- **Concepts.** Before Clang, the translator checks only that a type
  constraint `_ is C` names a concept, where `C` is not a name or names a
  declaration here that is not one (`constraint-not-concept`). A concept's
  arguments, satisfaction and constraints naming Cpp1 concepts are left to
  Clang, or with `-translate-only` to the Cpp1 compiler.
- **Checks left to the Cpp1 compiler.** A default followed by a parameter
  without one, a template `main`, a `requires` clause on a non-template
  function, a shadowed template parameter, a fold or `sizeof...` over a
  non-pack and an unexpanded pack are reported clearly by Cpp1.
- **Fixed-width aliases.** `i64` and `u64` are `std::int64_t` and
  `std::uint64_t`, whose fundamental types differ between platforms. A
  qualified `my::u16` is not an alias.

## Function expressions

- **`mutable` when a capture changes.** A call of a capture or of a
  member function on it (`rng$()`, `s$.get()`), a subscript, a range `for`
  over it and a dereference of a value of unknown type cannot be told
  const from non-const without the capture's type. The function expression
  is emitted without `mutable`, and Clang's decision round makes it
  `mutable` where an error in its body shows a use needs a non-const
  capture, one parse for each level of nesting through which a nested
  function expression changes it; with `-translate-only` it is `mutable`.
  Passing a capture to a call counts as a change unless every candidate is a Cpp2 function of this
  translation unit, which no Cpp1 code may overload, taking it `in` or
  `copy` (`std::size(v$)` counts), initializing from it an object of a
  type that may refer to it (any but a deduced, fundamental or pointer type
  or a callee's type parameter: `std::string` counts, as `std::span<int>`
  must) or assigning it to an object known to have one, and every other use the rule in
  LANGUAGE.md ("A function expression is `mutable` only when ...") does not
  know to be a read; the function expression is then `mutable`. A capture
  of a name the enclosing function sees as const changes only where the
  body writes it, whatever its type.
- **Calls through a function expression** see its parameters when it is
  called where it appears or through an object of a deduced type that it
  initializes, `f := :(inout t: T) = ...`. Through any other object, as
  `f: std::function<(inout t: T) -> void> = ...` or a copy `g := f;`, a last-use
  argument to its `inout` parameter is moved unless the decision round keeps it (see "Callee parameters come from Clang").

## `is`, `as` and `inspect`

- **Type subjects.** `T is X` is a compile-time query only when `T` is
  visibly a type: a template type parameter, a fundamental type, or a type
  declared here (or an alias of one), or a type-id marked `type`. Any other
  subject is a value, so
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
  function expression or for-comprehension (LANGUAGE.md,
  "`inspect` result type").

## Metafunctions

- **`@union`** with a move-only alternative keeps its copy members, since
  constraining them on copyability would work only in template unions.
- **Postfix `++`/`--`** counterparts are generated unless reflection sees a
  deleted copy constructor on a type declared here.
- **`@enum` values** must fit the underlying type, computed from literals.
  The underlying type is read from its spelling: a name other than `f32` or
  `f64`, or a `decltype`, may be an integer type, so it is left to Cpp1.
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

- **Declaration and definition order** follow the names that signatures,
  defaults and `requires` clauses mention, and words in Cpp1 lines. A
  function whose signature names, by the first part of a name, a word of
  a Cpp1 line or directive before it (after the leading lines), or that
  follows an `#include` or import there and names anything not declared in
  Cpp2, follows that line, since it may declare it; so does a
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
  constants (`namespace-scope-object-requires-type`), since a deduced type cannot be declared before its definition.

## Parsing without lookup

- **`<`.** `>=` and `>>=` after `<` in an expression are operators, since a
  template cannot be told from a comparison there; in a declared type they
  close the list.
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

The opt-in experiments ([EXPERIMENTS.md](EXPERIMENTS.md)), and `inspect`
patterns and condition bindings, rely on what is known in this translation
unit:

- `linear` is a typed check, with `use-after-move`: they read each name's
  type and each callee's parameter passing from Clang, in each
  instantiation, so they report nothing with `-translate-only`. The
  translator's own checks know a type when it is
  written, or deduced from a literal without a
  user-defined suffix (`"ab"s` and `5_km` may be of any type), `:T = v`, `x as T`,
  a constructor of a type declared here, an enumerator, of its `@enum` or
  `@flag_enum` type, a call of a function declared here
  with a written return type that its overloads viable for the call share,
  a name, qualified name (`E::a`) or member of known type, `new<T>(...)`
  and `unique.new<T>(...)`, a `std::unique_ptr<T>`, `shared.new<T>(...)`,
  a `std::shared_ptr<T>`, the address `x&` of a `T`, a `*T`, and the
  pointee `p*` of a `*T`, a `T`. A call of a function
  with named return values is of its result struct `f_ret`, or of the one
  value's type, and a member of that struct of the value's type. A local
  deduced from a whole name, `y := x`, is of `x`'s type however long a
  chain of such locals is. A member
  typed by a type parameter `T` of a class template declared here is of
  the type that the object's specialization gives for `T`: `o.text` of
  `o: rec<std::string>` for `rec: <T> type = { text: T; }` is a
  `std::string`, and `T` inside a member's type is replaced in the same
  way, `items: std::vector<T>` being a `std::vector<std::string>`, when
  each name of the argument finds the same declaration where the template
  is declared, where the member type's other names are looked up. A call
  of a pointer to a function is of its function type's result type, and a
  subscript of an object of a type declared here of the type its
  `operator[]` overloads share. An `inspect` is of its written result
  type. A built-in operator over operands of known arithmetic type is of
  an arithmetic type whose name is not known, so the checks that need the
  name, as `mixed-sign-comparison`, skip it, as they do a floating
  literal; a comparison or logical operator is a `bool`, and `main`'s
  `args` is a `cpp2::args`. Nothing else is known: no result of a standard or Cpp1 function or member (`v.size()`,
  `std::make_unique<T>()`, `std::get<0>(t)`, `o.value()`), no construction
  of a standard type, `std::string("x")`, no element or pointee of a
  standard type (`v[0]`, `it*`, `o*` of a `std::optional`), no range-for
  parameter and no destructured name. A call of a namespace function is
  not known when a Cpp1 line holds its name, which may declare another
  overload, or a using-declaration or using-directive of Cpp1 code's names
  may add one (also a Cpp1 line's `using namespace std;` outside Cpp1
  braces, which applies to the whole file), nor when it is unqualified and
  an argument's type may be of another namespace, whose functions of Cpp1
  code argument-dependent lookup may find. A standard type named through
  a namespace alias of `std` or of a namespace in it, `n::vector<int>` for
  `n: namespace == std`, also in a template argument or a function type,
  `std::optional<n::mutex>`, is that type wherever the checks recognize
  standard types, and so are `n::invoke(f, x)` and `n::apply(f, t)`.
  `std::getline(in, line)` counts as a read.
- `exclusivity` reads the passing of the function that Clang chose
  ([`experiments/exclusivity.md`](experiments/exclusivity.md)).
- `-checked-arithmetic` lowers every arithmetic operator to a helper whose
  overloads check integer operands and apply the plain operator to others.
- `inspect` patterns, and `sealed`, check exhaustiveness with the type Clang gives
  the subject, in each instantiation, and the declaration Clang binds each
  pattern to, so `is Opt<int>::some` covers no case of an `Opt<double>`. A
  case that is a class template is never covered. With `-translate-only`
  they do not check.
- `newtype`, `delegate` and `given` match declared types by spelling.
  `delegate` forwards only members of a non-template type declared here.
  `try-operator` reads the function's return type from Clang and leaves the
  failure conversion to Cpp1.
- `trait` checks satisfaction and the archetype with Cpp1 `static_assert`s.
- A condition binding is `auto&&`, whose type `use-after-move` and `linear`
  take from Clang to follow a move out of it.
