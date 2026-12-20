# Language Experiments

An experiment is an opt-in change to the Cpp2 language, such as a candidate
answer to a question in `OPEN_QUESTIONS.md`. Every experiment is off by
default, so the default language never changes.

## Using one

- Command line: `-experiment=name`, repeated for each experiment;
  `-experiment=all` enables every one, and `-experiment=list` prints them
  with their descriptions. An unknown name is an error. The flag is matched
  in full, unlike upstream's flags, so it does not shorten their unique
  prefixes.
- Language server: the `initialize` request's
  `initializationOptions: {"experiments": ["name", ...]}` applies to every
  document of the session; `"all"` enables every one. An unknown name fails
  `initialize` with `Invalid params`.
- An experiment that builds on another, such as `@given` on `@trait`, enables
  it: `-experiment=given` also enables `trait`. Experiments are independent
  otherwise, and new metafunctions are experiments like any other, so without
  the flag `@name` stays `unsupported-metaclass`.

There is no in-source switch. Cpp2 has no pragmas, and a file's meaning should
not depend on a comment; the build or editor configuration that chooses the
translator flags chooses the experiments too.

## Adding one

1. Add an entry to `all_experiments` in
   `include/cppfrontier/experiments.hpp`: its name, a one-line description,
   the `LANGUAGE.md` topic or `OPEN_QUESTIONS.md` entry it explores (or `none`),
   and the experiments it builds on, which must come before it. This is
   the only declaration; the command line, the language server and
   `-experiment=list` read the table.
2. In the core stage that changes, gate the change on the translation
   options: `options.experiments.enabled("name")`. The argument is checked
   at compile time, so a misspelled or removed name does not build. A stage
   that does not receive `translation_options` gets the `experiment_set`
   passed along (as `analyze_safety` does); every expression and type that
   lowering renders, in a body, a signature or a default argument, gets the
   program's experiments from its `lowering_context`. A metafunction
   names its experiment in the `metafunctions` table of `src/reflection.cpp`.
3. Put the experiment's own logic in its own file where it is more than a
   few lines, as `src/try_operator.cpp` and `src/trait_metafunction.cpp`
   do, and keep the gates in the core stages to a call or a branch.
4. A check is an entry in the check registry: one line in the table of
   `src/check/runner.cpp` with `.experiment = experiment_id{"name"}`, which
   runs it only when the experiment is enabled. A check that needs Clang's
   types or callees is a typed check (`check_phase::typed`; see
   [ARCHITECTURE.md "Adding a typed check"](ARCHITECTURE.md#adding-a-typed-check)).
5. Keep the default path unchanged and the change in as few stages as
   possible.
6. Test both behaviors: `[experiments][name]` cases in
   `tests/unit/experiment_name_test.cpp` (listed in `CMakeLists.txt`), and a
   port in `tests/ports/experiments/` with a `// flags: -experiment=name`
   line, which `tools/run-port.sh` passes to the translator, and where the
   default differs, `<port>_default.cpp2`, the program without the flag,
   changed only where the default requires. A port whose expected errors
   only a typed check reports also says `// errors-from: clang`, so that
   its `ports-gcc` run, with `-translate-only`, expects it to translate.
7. Write `docs/experiments/name.md`, linked from its entry below: what it
   enables, why that is useful, prior art in other languages or proposals,
   an example with its output, a grammar rule for any lexing or parsing
   change (in the `//G` notation of upstream's `parse.h`), and its rules and
   diagnostics. A diagnostic is shown as `file:line:col: error: message
   [code]`, the `-format-colon-errors` form with the code that the language
   server reports.

## Removing one

To drop it, delete its table entry; the build then names every
`enabled("name")` query and `experiment_id{"name"}`, and those branches,
its check registry entries and its own files go. To adopt it as the default
language, delete the entry and the queries, keeping the experimental branch
and dropping the `.experiment` of its registry entries, and state the rule
in `LANGUAGE.md`. Either way, move or delete its
tests. With no experiments left the table is `std::array<experiment, 0>{}`.

## Current experiments

Each name links to a page that explains the experiment with an example; the
entry here is the reference for its exact rules and implementation.

- [`nonnegative-literal-comparisons`](experiments/nonnegative-literal-comparisons.md) (`LANGUAGE.md` Comparisons): an integer
  literal of a signed type, possibly parenthesized, may be compared with `<`, `<=`, `>` or `>=`
  against an unsigned operand, as it may with `==`, `!=` and `is` by default,
  so `s > 0` is accepted for `s: std::size_t`; a negated one, `-1`, keeps the
  check.
  Such a literal is non-negative and converts to either signedness without
  changing its value. The typed check `operand-types` treats it as compatible with both,
  and the comparison is emitted as `cpp2::impl::cmp_less_literal` and its
  siblings instead of `cpp2::impl::cmp_*`; they reject `bool` operands as
  `cmp_*` does, but not mixed signedness (`runtime/experiments.patch`).
  A hexadecimal, octal or binary literal of an unsigned type, as
  `0xFFFF'FFFF`, keeps the check; `s > 0x7` is accepted. Touches `src/check/operand_types.cpp` and
  `src/cpp1_expression_renderer.cpp` (`either_sign_literal`).
- [`move-only-to-known-callees`](experiments/move-only-to-known-callees.md) ([`LANGUAGE.md` "Moves and last use"](LANGUAGE.md#moves-and-last-use), the alternative to moving
  into a callee whose parameter is not known): a definite last use that is a
  whole call argument, `f(x)`, is moved only when the callee takes it by
  value or rvalue reference. With Clang's check, the decision round decides
  it (`decide`, `call_oracle::takes_unmoved`): every parse rebuilds each
  call with its last-use arguments unmoved, and keeps unmoved in the next
  round a last use that the call so binds to neither a parameter taken by
  value or by rvalue reference (a `copy`, `move` or `forward` parameter of
  a Cpp2 function) nor the object of a `move this` member function, Cpp1
  functions, overloads and argument-dependent lookup included; a call that
  is ill-formed unmoved keeps the move. The object of a UFCS call `x.f()` is
  the first argument, and an explicit construction `T(x)` is a call. With
  `-translate-only` and in the language server, the translator decides from what it knows: `f` names
  functions of this program whose overloads viable for the argument count
  all have a `copy`, `move` or `forward` parameter there.
  Otherwise, as for `std::exchange(x, 0)`, `v.push_back(x)` and `x.size()`,
  the mention is a use that is not moved, and `move x` asks for the move. A
  last use in another position (`x + y`, `y := x;`, `:T = x`, `return x;`)
  still moves. Touches `src/clang/decide.cpp`, `src/clang/oracle.cpp` and
  `src/check/holder_sites.cpp` (`holder_sites::unmoved`).
- [`owning-last-use`](experiments/owning-last-use.md) ([`LANGUAGE.md` "Moves and last use"](LANGUAGE.md#moves-and-last-use)):
  a last use that a local used later may refer to moves only when the
  local's type owns its data, which the runtime's `cpp2::impl::owner`
  decides for a type the translator does not know; by default a class that
  `owner` does not know, as an unspecialized Cpp1 class, owns its data.
  The experiment wraps each holder as `cpp2::impl::known_owner<...>`, so
  such a class may refer and the name stays unmoved. A move-only value kept
  unmoved then fails `last_use_argument`'s static assertion until it is
  written `move x`. Touches `src/cpp1_expression_renderer.cpp`
  (`last_use_text`), `src/lowering.cpp` (`owned_data_list`, which lists
  every type's data under the experiment) and `runtime/cpp2util.h`
  (`known_owner`).
- [`defer`](experiments/defer.md) (none): `defer statement;` or `defer { ... }` runs its body when the
  enclosing block exits, by falling off its end, a jump or an exception, in
  reverse order of registration. It lowers to a `cpp2::finally` guard holding
  a `[&]` lambda. A body that returns, or breaks or continues out of itself,
  is `defer-control-flow`; a `defer` outside a function body is `defer-scope`;
  while enabled, `defer` cannot be declared (`defer-name`). Without the
  experiment, `defer` beginning a statement before a block or an operand,
  `defer { ... }` or `defer f();`, is `experiment-statement`, which names the
  experiment, and `defer` is otherwise an ordinary name. A name the body
  mentions has no definite last use in its block, and the safety analysis
  (initialization, `use-after-move`, `linear`) analyzes the body where a
  path leaves the block: at its end and at `return`, `break` and `continue`,
  in reverse order. Only these normal exits are checked, not an exit by an
  exception, so a defer body may read a deferred local that a later
  statement initializes if an earlier statement throws. In a function with a
  defer, postconditions are checked after the defers have run, on every exit
  path: the guard that checks them is declared after the named return values
  and before any defer, and its destructor runs them. `return s;` of a name
  that a defer registered before it in an enclosing block or a postcondition
  mentions lowers to `return std::as_const(s);` (in a `-> forward`
  function, to `return s;`, or to a copy of a local the `-> forward _`
  function returns by value), and named return values
  are copied rather than moved: with Cpp1's implicit move on return the
  defer would see `s` moved from, and its change to `s` would reach the
  result only under NRVO. So the defer sees `s` intact and the result is the
  value at the `return`; a move-only `s` that a defer or, in a function with
  a defer, a postcondition mentions cannot be returned. Touches the line
  classifier (`src/source.cpp`), the parser (`parse_defer`), `ast.hpp`
  (`defer_statement`), `src/ir_builder.cpp`, `src/safety.cpp` (last uses) and
  `src/lowering.cpp`.
- [`unsafe`](experiments/unsafe.md) (none): `unsafe { ... }` is a block in which everything lexically
  inside, function expressions and string interpolations included, is
  translated as with `-no-null-checks`, `-no-div-zero-checks`,
  `-no-subscript-checks` and `-no-comparison-checks` (so a mixed-sign
  comparison is accepted too), and without checked arithmetic
  (`lowering_context::unchecked`); it lowers to a plain block marked `// unsafe`,
  and the checks resume after it. Outside a function body it is
  `unsafe-scope`; `unsafe` not followed by `{` stays an identifier. Without
  the experiment, a statement `unsafe { ... }` is `experiment-statement`,
  which names the experiment. Touches
  the line classifier (`src/source.cpp`), the parser (`parse_unsafe`,
  `skip_misplaced_statement`), `ast.hpp` (`unsafe_block`),
  `src/ir_builder.cpp`, `src/flow/last_use.cpp` (last uses, as a block),
  `src/check/operand_types.cpp` (`check_operand_types`), `src/lowering.cpp` and `src/emitter.cpp`.
- [`destructuring`](experiments/destructuring.md) (none): `(a, b) := value;` binds the elements of a
  tuple-like value to deduced locals, lowering to `auto [a, b] = value;`; `_`
  binds a `[[maybe_unused]]` generated name. It is its own statement form,
  `destructuring_statement`, and each name is an ordinary local for name
  lookup and initialization. A name's definite last use, including
  `return a;`, is `CPP2_FORWARD(a)`: it moves an element held by value and
  copies one bound by reference, as through `std::tie`, which a move would
  empty; passing one of a known object type to an `inout` parameter there is
  `inout-last-use`. A name refers to what the initializer does when the
  initializer holds an iterator or a view as a local's would ("Never moved"
  in LANGUAGE.md), so after `(lo, hi) := std::minmax_element(v.begin(),
  v.end());` a later mention of `lo` keeps `v` from being moved. Rejected at file, namespace and
  type scope, with fewer than two names, duplicate names, a declared type or
  a list initializer. Without the experiment, the statement in a function
  body is `experiment-form`, which names the experiment. Touches the line classifier (`src/source.cpp`), the
  parser, `ast.hpp`, `src/ir_builder.cpp`, `src/scope_model.cpp`,
  `src/safety.cpp` and `src/check/`, `src/lowering.cpp`, `src/pretty_print.cpp` and the
  statement walks of the metafunctions.
- [`trait`](experiments/trait.md) (none): metafunctions `@trait` and `@impl`. A `@trait` type of
  bodyless `this` or `inout this` functions, declared at namespace scope
  (`trait-scope`), becomes a C++20 concept, all generated as Cpp2: `Trait`
  calls `Trait_calls<T>::__cpp2_satisfied()`, which requires each function
  as a member or as a free function that UFCS reaches (`x.f()` tries
  `f(x)`); `Trait_archetype` has exactly the trait's functions; and
  `dyn_Trait` is a type-erased value holding any type that satisfies the
  trait, through an inner `@interface` and a model template that calls each
  function through `Trait_calls`. `Trait_calls` is an ordinary generated type,
  defined after the Cpp2 functions it names are declared, so it sees a
  function given anywhere, and before the declarations that name the trait's
  concept, so a constrained type template such as `Box<Circle>` may be named
  in a signature, a data member or a namespace-scope object. A trait function returns
  void (a non-void implementation's result is discarded), `-> T` or
  `-> forward T`, and has no default arguments, contracts, or `forward` or
  deduced parameters. A declaration named like a generated one in the
  trait's scope is `trait-generated-name`. `@impl<Trait>` on a type, or a
  marker `M: @impl<Trait, Type> type = {}`, adds `static_assert(Trait<Type>)`.
  A namespace-scope function template whose template parameters are all
  traits gets a `static_assert` that instantiates it with the archetypes, so
  its body is checked against the trait. These checks are trailing Cpp1 text
  (`ir_declaration::trailing_cpp1`), emitted after every function definition,
  since Cpp2 has no namespace-scope `static_assert`. Traits are resolved by
  name lookup where `@impl` and `@given` name them, and a trait used as a
  type, or within one, of an object, parameter, return value or type alias is
  `trait-as-type`. Touches
  `src/trait_metafunction.cpp`, `src/reflection.cpp` and `src/emitter.cpp`.
- [`given`](experiments/given.md) (none; builds on `trait`): metafunction `@given`.
  `G: @given<Trait, Type> type = { f: (x: Type, ...) = ...; }` implements a
  trait for a type from outside it: its functions take the instance first
  instead of `this`, and become free functions following `G`, which is left
  an empty marker. A function's first parameter is written with a type
  (`given-instance-parameter` otherwise, or when it names the function's
  own template parameters); when it is spelled otherwise than the given's
  type, a `static_assert` after the function has the compiler check that it
  is that type, as through an alias. A given
  defines every function of its trait
  (`given-missing-function`) and is declared in the namespace that declares
  the trait (`given-scope`), so the trait's concept and `dyn_Trait` find its
  functions. UFCS reaches them where ordinary lookup finds a free function:
  inside that namespace, through a `using`, or through argument-dependent
  lookup for a class type; elsewhere, `n.show()` on an `int` does not find
  `lib::show`. Touches `src/trait_metafunction.cpp` and `src/reflection.cpp`.
- [`adt`](experiments/adt.md) (none): metafunction `@adt`, a sum type whose cases are bodyless
  functions `Circle: (r: double);`. Each case becomes a nested `@struct`
  with those fields and `==` (and `<=>` in an ordered type such as
  `@value`), built as `Circle(1.0)`; the type holds a `std::variant` of the
  cases, converts implicitly from each, and has `is_Case()` and `as_Case()`
  accessors. Unless it declares `(out this, that)` or is `@copyable` or a
  value, its copy and move are Cpp1's, so a case may hold a move-only field
  such as `std::unique_ptr` of the type itself; a `@value` default-constructs
  to the first case. The runtime overloads `is` and `as` for such types
  (`runtime/experiments.patch`), so `inspect` and `x as Case` work
  unchanged. Diagnostics: `adt-case-form`, `adt-duplicate-case`, `adt-empty`,
  and `metafunction-combination` for data members or cases an earlier
  metafunction generated (`@enum @adt`).
  Touches `src/reflection.cpp` (`apply_adt`) and `runtime/cpp2util.h`.
- [`patterns`](experiments/patterns.md) (none): an `is` alternative of `inspect` may destructure,
  `is T(a, _)` (a structured binding of `s as T`) or `is (a, b)` (of the
  subject), list alternatives `is A | B` (types or values), bind `is T as c`,
  and add a guard `is T(r) if r > 1.0`; the parser puts each part in a slot
  of the alternative (`inspect_alternative_of`). A destructuring lists names
  and `_` and is not combined with `|`, and `_` takes neither. The bound
  names hide outer ones in the guard and the value, where name lookup
  finds them (`scope_model`), so a function expression there captures them
  as `n$`. Alternatives lower to
  independent `if`s so a failed guard falls through, in a template an
  alternative binding `s as T` (`cpp2::impl::bound_value` in
  `runtime/cpp2util.h`, the subject itself for a template `T`) is left out
  where that conversion is invalid or yields `nonesuch`, one binding the
  subject itself (for a concept or a list `A | B`) where every test of its
  types and concepts is statically false, a tuple pattern is left out
  where the subject is not a tuple-like type, an array or an aggregate with
  one element per name (`cpp2::impl::destructurable` in
  `runtime/cpp2util.h`; outside a template Clang still checks its
  structured binding, whose error is `invalid-inspect`), and a chain
  without an alternative matching anything, other than such a tuple
  pattern, ends in `std::terminate()`, after a `static_assert` that one
  of its unguarded tuple patterns, if any, takes the subject apart. Only an
  unguarded `_` or tuple pattern, with or without `as c`, matches anything;
  `validate_cpp2` still requires one in every inspect, and
  `check_inspect_patterns` defers that error to a typed check after Clang,
  `check_inspect_exhaustiveness`. In each instantiation, it reads the type
  of the subject (any expression: a name, `this`, a member, `p*` of a
  pointer or smart pointer, a call) and the class or value each unguarded
  pattern names from Clang's facts. When the subject's type is an `@adt`
  or `@enum` type (the cases reflection records in `sum_cases`; a
  `@flag_enum` has none), the inspect needs no `is _` if the patterns name
  every case of that type, as `Opt<int>::none` is a case of an `Opt<int>`
  and of no other `Opt`; otherwise it is `inspect-not-exhaustive` with the
  missing ones. Another subject type, or one Clang's facts do not give
  outside a template, is `invalid-inspect`; a template that is never
  instantiated is not checked. With `-translate-only` there are no facts,
  so an inspect without `is _` is not checked, and one that matches nothing
  at run time calls `std::terminate()`. Without the experiment the new forms are `invalid-inspect`. Touches
  `src/expression_parser.cpp`, `src/cpp2_validation.cpp`,
  `src/cpp1_expression_renderer.cpp` (`render_inspect`), the checks in `src/check/`
  (bindings are not mentions), `src/reflection.cpp` (`sum_cases`),
  `src/inspect_patterns.cpp`, `src/check/runner.cpp`, `src/translator.cpp` and
  `runtime/cpp2util.h`.
- [`try-operator`](experiments/try-operator.md) (none): a postfix `e?` unwraps a `std::expected` or
  `std::optional` and returns `cpp2::try_failure(e)` (`std::unexpected` of
  the error, or `std::nullopt`) from the enclosing function when there is no
  value. Each operand is hoisted into `auto&& __cpp2_try_N =
  cpp2::try_hold(e); if (!N) return ...;` before its statement, on the same
  line, and the use reads `*N`; `try_hold` keeps an lvalue `e` a reference and
  moves an rvalue into a value, so an xvalue into a temporary, as in
  `std::get<0>(make())?`, does not dangle; each value that the operand refers
  into through member accesses, subscripts, member calls, postfix operators
  and `as` casts, the value it begins with and each call and cast on the
  way, as `make()` and `make().all()` in `make().all()[0]?`, is hoisted
  first, innermost first, as `auto&& N = make();`, and read as
  `CPP2_FORWARD(N)` (`try_roots`). Hoisting evaluates every `?`
  operand of a statement before the rest of it, so in
  `std::cout << step() << get()?;` `get()` is called before `step()`, and
  `step()` is not called when `get()` fails.
  `runtime/cpp2try.h` is included when lowering hoists an operand. `?`
  outside a function body statement that can return early, as in a
  condition, a defer body (which runs in a scope guard), a comprehension's
  guard or value (which run in a lambda), a `$` capture, `half(x)?$` or
  `(half(x)? + 1)$`, a `static` local, a contract, a
  parameter default, a requires clause or a named return value, is
  `try-operator-context`, whose message for `half(x)?$` suggests capturing
  first, `half(x)$?`; in a function with a deduced return type or named
  returns it is `try-operator-return-type`, as it is after Clang, in each
  instantiation, when the declared return type is not a class
  `std::expected` or `std::optional`, whatever alias names it (a typed
  check; with `-translate-only`, the Cpp1 compiler rejects the
  `try_failure` return unless the type converts from it), and right of `&&`
  or `||` `try-operator-short-circuit`. While enabled, a Cpp1 `c ? a : b` is
  a parse error rather than `cpp1-conditional-operator`. Without the
  experiment, a `?` before `)`, `;`, `,`, `.` or `]` or at the end of an
  expression is `experiment-operator`, which names the experiment.
  Touches `src/expression_parser.cpp` (through `token_cursor::expression`),
  `src/cpp2_validation.cpp`, `src/cpp1_expression_renderer.cpp`
  (`render_try`), `src/lowering.cpp` (hoisting), `src/include_policy.cpp`,
  `src/safety.cpp` (the early returns), `src/try_operator.cpp` and
  `src/check/runner.cpp`.
- [`newtype`](experiments/newtype.md) (none): `@newtype<U>` makes a distinct value type holding one `U`
  in the private member `value`, with an explicit constructor from `U` and no
  assignment from it, copy, `<=>` and an explicit conversion to `U` (the
  only Cpp1 text, as Cpp2 spells none), which `x as U` calls; a
  member named `value` is `newtype-member-name`. `@quantity<U>` adds
  same-type `+ - += -=`, unary `-`, scaling by `U`, `k * q` as an
  `operator*` at namespace scope after the outermost enclosing type, found by
  argument-dependent lookup (so a nested quantity must not be private or
  protected, or be in a template type, `quantity-scope`) and the ratio of two
  quantities, each operator computing its result by a compound assignment to
  a `U`. `@unit<U, L, M,
  T, ...>` makes the type an alias of `cpp2::quantity<U, cpp2::dims<...>>`
  from `runtime/cpp2units.h`, where `*` and `/` add and subtract exponents and
  `/` and `/=` of an integer quantity check that the divisor is not zero; a
  unit is its dimensions, so two non-template `@unit` types with the same
  underlying type and exponents, which would be one type, are
  `unit-duplicate`. `@newtype` and `@quantity` combine only with
  `@hashable` and `@delegate` after them and `@print`, and `@unit` only
  with `@print` (`newtype-composition`). `x as T` between two such types
  has no conversion, which Clang's check reports by type as
  `as-no-conversion` (the Cpp1 compiler with `-translate-only`). The runtime gains
  `as<C, literal>()` for a type that declares `cpp2_newtype_rep` (only these
  types do), so `7 as Count` works, and `as_<U>(x)` converts such an `x` to
  its `cpp2_newtype_rep` `U` by the conversion function, which `U{x}` would
  take as an initializer_list's element, and, for an arithmetic `U`, to
  another arithmetic type as `U` converts, so `c as i64` of a
  `@newtype<i32>` widens. Touches `src/reflection.cpp`
  (`apply_newtype`, `apply_unit`, no converting assignment in
  `generate_value_set`), `src/emitter.cpp`
  (the include), `include/cppfrontier/ir.hpp`
  (`ir_declaration::generates_no_assignment`) and `runtime/cpp2util.h`.
- [`checked-arithmetic`](experiments/checked-arithmetic.md) (none): every `+`, `-`, `*`, `/`, `%`,
  unary `-`, `+=`, `-=`, `*=`, `/=`, `%=`, `++` and `--`, except in a chain of
  literals, a type, a `requires` clause or a pack expansion's pattern, lowers to the `cpp2::checked_*` helpers of `runtime/cpp2checked.h`.
  Their overloads on the operands' Cpp1 types check two integers, reporting an
  `arithmetic_safety` violation when the result does not fit the type of the
  plain operator (or, for the compound forms, the stored-to type), and apply
  the plain operator to any other operands. `/`, `%`, `/=` and `%=` likewise
  report `MIN / -1` and `MIN % -1`, and a result that a negative operand made
  unsigned changes (`-6 / 2u`), next to the division-by-zero check. An
  `unsafe` block keeps the plain operators. Unsigned arithmetic is checked
  too, so `i - 1` for `i: u32 = 0` is a violation; arithmetic meant to wrap,
  such as a hash, calls `wrapping_add`, `wrapping_sub` or `wrapping_mul`
  (`h.wrapping_mul(p)`), which compute the plain operator's result modulo 2^N
  and are support names like `unchecked_div`. `a << n` and `a >> n` lower to
  `cpp2::checked_shift(a) << n`, which for an integer `a` reports a count
  that is negative or not less than the promoted width and otherwise passes
  `a`, such as a stream, to the operator, except for a literal count, which
  the compiler checks; `<<=` and `>>=` lower to
  `checked_shl_assign` and `checked_shr_assign`. `T(x)` that converts by
  `static_cast`, other than of a literal, converts
  `cpp2::checked_conversion<T>(x)`, which reports a floating-point value out
  of an integer `T`'s range. Touches
  `src/cpp1_expression_renderer.cpp` (`render_checked_arithmetic`,
  `render_checked_shift`, `checked_conversion`, `wrapping_names`), `src/include_policy.cpp`, `src/lowering.cpp`,
  `src/emitter.cpp`, `runtime/cpp2checked.h` and `src/clang/idioms.cpp`
  (`checked_operator`, which binds a helper call as its operator).
- [`delegate`](experiments/delegate.md) (none): `@delegate<member>` generates, for each public function
  of the data member's type and its Cpp2 non-template bases that takes an
  `in` or `inout` `this` and is not an operator, special member or
  generated `cpp2_` implementation function, a forwarding function with the
  same name, template parameters, parameters and return form that calls
  `this.member.f<Ts>(args...)`, as ordinary IR members, without default
  arguments: one for each number of trailing defaults passed. Names in its
  parameter types, return type, template parameters and
  `requires` clause that name a declaration
  of the member type's scopes, file scope included (a type, namespace,
  alias, object or function), other than the function's own parameters and
  the template parameters of the templates enclosing it, or a name a
  using-declaration there declares or a using-directive there brings from a
  namespace declared beside it, are qualified from
  the global namespace (`::lib::Counter::Kind`, a template by its template
  parameters, `::Stack<T>::Store::Size`), and named return values
  return the member type's `f_ret`, `f_ret<Ts>` for a function template. A
  function the type has or another of its metafunctions generates is kept,
  `@delegate<member, f, g>` forwards only those (one it cannot forward is
  `delegate-not-forwardable`), and a name two `@delegate`s would forward is
  `delegate-ambiguous`. The member's type must be a non-template type of this
  translation unit, nested in no template that does not enclose the type,
  and not enclosing the type, or an alias or using-declaration of one, as
  Cpp1 lookup finds it (`delegate-unknown-type`, `delegate-template-type`,
  `delegate-enclosing-type`); its metafunctions are applied first, so the
  functions they generate are forwarded wherever it is declared.
  Touches `src/reflection.cpp` (`apply_delegate`).
- [`use-after-move`](experiments/use-after-move.md) (none): a typed check (`check_use_after_move`),
  which runs with Clang's check of the translation (not with `-translate-only`),
  is a flow analysis of each function body that follows explicit moves
  (`move x` arguments) of locals,
  destructuring bindings, non-`in` parameters (of functions, statements,
  range `for` loops and handlers), and captures `x$` within one call of
  their function expression's body, whose type Clang gives as not a scalar
  (moving a scalar copies it). A template is checked in each instantiation,
  with the types of that instantiation, and a report names it, `(in
  \`f<int>\`)`; a template that is not instantiated is not checked. A later mention before
  the name is assigned again (`x = ...`, `out x`) is `use-after-move` when
  every path moved it and `use-after-maybe-move` when some path did, reported
  once per move; a name moved and mentioned again in one statement is
  `use-after-move`, unless C++ reads the mention before the move (an earlier
  operand of `&&` or `||`, an `inspect` subject before the value of an
  alternative that binds nothing, an earlier alternative's pattern or guard). A mention
  of a let-else name, a condition binding or a local of a type visibly a
  reference reads the local it refers into. A loop is
  analyzed again from the join of the states reaching it and its next
  iteration: a use found there of a move made inside the loop is
  `move-in-loop`, and after the loop the name may have been moved; a move
  in the guard or value of a for-comprehension of a name declared outside
  it is `move-in-loop` too. A path
  that leaves (`return`, `break`, `continue`, `throw`, and the early return
  of a hoisted `?`) does not reach the code after its statement; returning
  reads the named return values and what the postconditions mention. Inspect alternatives are separate paths,
  and a `try` handler starts from the join of the states the try block may
  throw from. Touches `src/use_after_move.cpp`.
- [`linear`](experiments/linear.md) (none): `@linear` rejects a copy `operator=` (`linear-copy`),
  generates a missing memberwise move constructor and move assignment,
  deletes the copy functions, and gives a type that writes no constructor a
  defaulted default constructor; it cannot follow a metafunction that
  generates the copy functions or leaves them to Cpp1, such as `@value` or
  `@struct`, nor such a one follow it (`metafunction-combination`). The typed check of `use-after-move`
  then follows each value of a `@linear` type of this translation unit
  (without needing that experiment, as `check_linear`): a local, binding or
  non-`in` parameter whose type Clang gives as that type, in each
  instantiation as for `use-after-move`, including a range
  `for` parameter over a `std::vector<T>`, and a let-else name whose value
  is a temporary or is led by a local or a `copy`, `move` or `forward`
  parameter. A `move`, `copy` or `forward`
  parameter must be consumed exactly once. A value is consumed only by being a whole
  argument for a `copy`, `move` or `forward` parameter of the function Clang
  chose for the call, Cpp1 functions included (a parameter taken by value or
  by rvalue reference; including `this` of a UFCS call `x.f()` for a `move
  this` member, and the first parameter of the free `f` it chose), or of a
  call Clang could not resolve, which it reports, a whole
  initializer (including a capture `x$`), `return x;`, or `move x`; a mention
  in a contract never consumes, and reading a part never does, so a function
  ending a value's life passes it on, such as to a `move this` member. A
  path leaving the value's scope without consuming it, assigning over it
  (`x = ...`, `out x`) before it is consumed, or passing it on without
  `move` in a defer body or a loop that does not declare it, or as a
  let-else name, which refers into its value, which does not move it,
  is `linear-not-consumed`; an
  `inout` or `out` parameter instead must not be left moved from. A second
  consumption is `linear-consumed-twice`, and so is consuming a capture
  `c$` in a function expression's body, which each call sees; a path
  ending in `throw` is not checked. Touches `src/reflection.cpp` (`apply_linear`) and `src/use_after_move.cpp`.
- [`exclusivity`](experiments/exclusivity.md) (none): `check_exclusivity`, a typed check that runs
  with Clang's check of the translation (not with `-translate-only`),
  rejects a call that passes an object `inout`, `out` or `move` to a function
  declared in the translated file while another argument of the call
  mentions that object or a part of it (`exclusivity-violation`, at the later
  argument). The passing is that of the function Clang chose, in each
  instantiation of a template, and library functions are not checked.
  Objects are locals, parameters, namespace-scope objects, members,
  inherited or not, as `m`, `this.m` or `T::m`, `this`, also named
  qualified, and a function expression's captures in its body; distinct parts `x.a` and `x.b` of an object are disjoint. A
  statement or range parameter, a let-else name, a pattern test's binding or
  a local that refers to an object is that object, or an element of it that
  overlaps all of it; one that a for-comprehension initializes, with a type
  that does not own its values, is an element of its range; and a use of a name an inspect alternative binds is a
  use of its subject. A mention is any outside a compile-time context (`sizeof`, `decltype`, template
  arguments), including captures and string interpolations. The receiver of
  a member or UFCS call, `x.f()`, `(x).f()` or the implicit `this` of
  `f()`, and the left operand of an operator such as `x += y`, is the
  first argument. Parts are member paths of the expression tree.
  Touches `src/exclusivity.cpp` and `src/check/runner.cpp`.
- [`interface-defaults`](experiments/interface-defaults.md) (none): a function of an `@interface` type may have a
  body, which makes it `virtual` with that body as its default
  implementation; a bodyless function stays pure virtual. When no function is
  pure, the generated default constructor is `protected`, so the type still
  cannot be created directly. A function without `this` is
  `interface-function-this` with or without a body, and a constructor with a
  body is still `interface-function-body`, since it cannot be virtual.
  Touches `src/reflection.cpp` (`apply_interface`).
- [`sealed`](experiments/sealed.md) (none; builds on `patterns`): metafunction `@sealed` on a
  `@polymorphic_base` or `@interface` type at namespace scope closes its
  hierarchy to this translation unit. Its derived types are the types in its
  scope whose base names it; after reflection, `seal_hierarchies` makes every
  constructor of the base private and declares each derived type a friend
  (the generated member `__cpp2_sealed_friends`), and records the derived
  types as the base's `sum_cases`, so an `inspect` whose subject's type
  is `Shape` in Clang's facts (as `patterns` checks it) and that covers
  each needs no `is _` (a case that is itself
  `@sealed` is covered when each of its cases is, and a class template case
  is covered by no pattern), and `inspect-not-exhaustive`
  lists the missing ones. Diagnostics:
  `sealed-not-polymorphic`, `sealed-template`, `sealed-scope` (nested in a
  type), `sealed-derived-scope` (a derived type in another scope) and the
  warning `sealed-no-derived`. Touches `src/reflection.cpp` (`apply_sealed`,
  `seal_hierarchies`, `sealed_derived_types`) and `src/inspect_patterns.cpp`.
- [`lazy`](experiments/lazy.md) (none): `name: lazy T = init;` at namespace or type scope declares an
  object whose initializer runs on its first use, exactly once
  (`std::call_once`), which avoids the static initialization order problem.
  `lazy` takes the slot before the type, as `final` does before `type`, and
  only when a type follows it. The object lowers to a constant-initialized
  `cpp2::lazy<T>` holder from `runtime/cpp2lazy.h` whose initializer is a
  captureless lambda returning `:T = init`; a namespace-scope object keeps the
  `extern` declaration and late definition, and a type-scope one is a
  `static` member defined `inline` after the types, which generated and
  memberwise functions leave out, and which is no enumerator or alternative.
  A use renders as `name.value()` where lookup of the (qualified) name finds the lazy object,
  also through a using-declaration,
  so a local or member that hides it is left alone; every mention is
  rewritten the same way, default arguments and signatures included.
  Diagnostics: `lazy-scope` (a local), `lazy-initializer` (no `=`
  initializer, or `==`), `lazy-type` (a deduced type). Without the
  experiment `lazy` is an ordinary type name, and `lazy` before a type is
  `experiment-form`, which names the experiment. Touches the parser
  (`consume_lazy`, `src/statement_parser.cpp`), `ast.hpp`
  (`declaration_signature::is_lazy`), `src/cpp1_expression_renderer.cpp`
  (`names_lazy_object`) and `src/emitter.cpp`.
- [`comprehension`](experiments/comprehension.md) (none): `for range do (x) [if guard] yield value` is an
  expression, and `for ...` in place of `yield value` nests a generator. It
  parses as `expression_kind::comprehension` and lowers to
  `cpp2::comprehend(range, [guard,] value)`, or `cpp2::comprehend_bind` for a
  nested generator, with the guard and value as lambdas over
  `auto const& x` that capture by reference (nothing outside a function) and
  copy the names bound by enclosing generators, so like a function
  expression it is not allowed in a template's signature or a `requires`
  clause. `runtime/cpp2comprehension.h`, whose functions are `constexpr`,
  makes a range a lazy `filter | transform` (`| join`) view and a type with
  `.and_then` and `.transform` (`std::optional`, `std::expected`) a monadic
  chain; a guard on an `expected` is a `static_assert`. An lvalue range the
  view cannot hold, such as a move-only view passed `in`, is referred to by
  `std::ranges::ref_view`. A list range `(a, b)` or `(xs...)`, also in
  grouping parentheses, is a `std::array` the view holds; an empty one,
  `()`, is `empty-list`. A view that outlives
  the locals its lambdas mention dangles, as any Cpp1 view would. The bound
  name hides outer names in the guard and value, where name lookup finds it
  (`scope_model`): it is not a mention for the safety analyses and is
  rendered as is. Nothing inside a comprehension is moved from, a capture
  `x$` of a function expression in its guard or value included, which is
  taken once per element (`comprehension_capture_last_use` port), nor, while a
  local or statement parameter that holds the view is used, a name it
  mentions (`src/check/holder_sites.cpp`, `holds_view`). A `for` in an
  expression that is not a comprehension is `comprehension-yield`;
  `x := for ...` is an initializer rather than a loop label, and a loop
  header skips brackets, so `for (for xs do (x) yield x) do (y)` works.
  Without the experiment, `for` in an expression is `statement-as-initializer`,
  or `experiment-form`, which names the experiment, when a `yield` follows.
  Touches `src/expression_parser.cpp` (through `token_cursor::expression`),
  `src/parser_context.cpp`, `src/statement_parser.cpp`,
  `src/cpp1_expression_renderer.cpp` (`render_comprehension`),
  `src/mentions.hpp` (`for_each_mention`), `src/include_policy.cpp` and
  `src/emitter.cpp`.
- [`type-operators`](experiments/type-operators.md) (none): in a type position (an object, parameter or return
  type, a `type`-marked template argument, a type alias's target, an `inspect`'s
  result type) `A | B` is a union type
  and lowers to `std::variant<A, B>`; `|` binds loosest, `*` and `const`
  apply to one operand, and a parenthesized operand groups. In a template
  argument `|` and `&` are Cpp1 operators, as in `std::bitset<A | B>`,
  unless the argument is marked `type`: `std::vector<type int | std::string>`,
  `std::vector<type (*int) | long>`;
  an unmarked argument with an operand that can only be a type is
  `type-operator-argument`. A written nested
  union is flattened, alternatives spelled alike in Cpp1 are kept once, and
  a union left with one alternative is that type; a union named by an alias
  stays one alternative. In a constraint, a template parameter `T: A & B` or
  `_ is A | B`, `&` and `|` are a conjunction and disjunction of concepts;
  Cpp1 has no `A & B auto`, so the parameter becomes `typename T` (or
  `auto`) and the check `A<T> && B<T>` goes into the declaration's `requires`
  clause, joined with a written one by `&&`; a local `x: _ is A | B = v`, a
  namespace-scope constant `m: _ is A | B == v`, and a loop or statement
  parameter become `auto x` and a `static_assert`. Each operand is checked by
  `constraint-not-concept`. Diagnostics: `type-operator-single` (an operand
  missing; outside a constraint, `int&` stays `cpp1-reference-type`) and `type-operator-constraint` (`&` in a type position). Without
  the experiment the operators stay Cpp1 text. Not covered: operators in
  expressions (`x is (A | B)`, `as` targets), where `|` and `&` keep their
  meaning. Code a metafunction generates is parsed with the same
  experiments, so its members may have union types, as may the type of a
  `@given` or an `@impl` marker. Touches
  `src/type_model.cpp` (`union_type`, `intersection_type`,
  `type_parse_options`), the parser (`type_end`, `syntax_type`,
  `template_parameters`, type aliases), `ast.hpp`
  (`template_parameter::constraint`), `src/cpp1_type_renderer.cpp`,
  `src/constraint_checker.cpp` and `src/lowering.cpp`.
- [`condition-bindings`](experiments/condition-bindings.md) (none; builds on `patterns`): an operand of the
  top-level `&&` chain of an `if`, `else if` or `while` condition may be a
  pattern test that binds, `v is T as n`, `v is T(a, _)` or `v is (a, b)`,
  with `patterns`' forms; the expression parser makes it a `pattern_test`
  node whose second child is an `alternative`. The names are `auto&&`
  references in scope in the later operands and the guarded body only
  (`if_form::bindings`, `loop_form::bindings`; `scope_model::add_bound`).
  As in an alternative, a test whose bindings are invalid for a template's
  subject fails without them being compiled.
  A pattern test anywhere else is `condition-binding-position`, including
  under `||`, `!` or parentheses, and in `do`-`while`, `next`, `if
  constexpr` and `for`; a binding that is not a name, `as _` and a name
  bound twice are `invalid-condition-binding`. The subject is evaluated
  once and never moved, after each temporary it refers into is held as a
  statement parameter's are, so in `if make().get() is T as t` the
  `make()` result lives as long as `t`, and while a binding is used the names the subject
  mentions are not moved either; an `as` binding's definite last use
  forwards it. A chain lowers to nested `if`s, with a flag when there is an
  `else`; a `while` to `for (;; next) { ...; if (!(test)) break; ... }`.
  Without the experiment the forms keep their errors (`mixed-is-as`,
  `juxtaposed-operands`); a `mixed-is-as` whose `as` names a binding names the experiment. Touches `src/expression_parser.cpp`
  (`pattern_test`), `src/parser_context.cpp` (`check_pattern_tests`),
  `src/statement_parser.cpp`, `src/translator.cpp`, `src/ir_builder.cpp`,
  `src/scope_model.cpp`, `src/mentions.hpp`, `src/check/holder_sites.cpp`
  (`reachable`), `src/flow/last_use.cpp` (`find_local_last_uses`), `src/cpp1_expression_renderer.cpp`
  (`render_cpp1_condition`) and `src/lowering.cpp` (`render_bound_if`,
  `render_bound_while`).
- [`let-else`](experiments/let-else.md) (none): a local declaration
  `name := value as T else { ... }`, or with `destructuring`
  `(a, b) := value as T else { ... }`, declares `name` when `value is T`
  and otherwise runs the block. No `;` follows the block. The statement
  parser (`parse_let_else`) parses the part before `else` as the
  declaration it spells and stores the block in the form's `else_body`
  (`is_let_else`), which `for_each_nested_list` visits, so the `defer` and
  `try-operator` rules apply in it. The initializer must be one `value as
  T` (`let-else-initializer`), and the safety pass checks that the block
  does not complete normally, by the paths and the calls that do not
  return of the missing-return check (LANGUAGE.md, "Every path returns a
  value"): `return`, `throw`, `break`, `continue`, a call of a function
  that does not return, or a `while true` loop that no `break` leaves, on
  every path (`let-else-falls-through`). The names
  are declared at a scope item after the statement, so they are not in
  scope in the initializer or the block. The flow analyses treat the block
  as a path that leaves; the names are references into the value, which is
  not moved while they are used, `name` is forwarded at its last use and
  destructured names are never moved. It lowers to `auto&& __cpp2_let_L_C =
  value; if (!cpp2::impl::is<T>(...)) { ... } auto&& name =
  cpp2::impl::as<T>(...);`, after each temporary `value` refers into is held
  as a statement parameter's are. Without the experiment a declaration
  whose initializer holds an `as` before `else {` is `experiment-form`,
  which names the experiment. Touches `src/statement_parser.cpp`,
  `ast.hpp`, `src/ir_builder.cpp`, `src/scope_model.cpp`, `src/safety.cpp`, `src/check/dangling.cpp`,
  `src/check/holder_sites.cpp` (`let_else_initializer`), `src/cpp1_expression_renderer.cpp`
  (`render_cpp1_let_else`) and `src/lowering.cpp` (`render_let_else`).
- [`next-list`](experiments/next-list.md) ([`LANGUAGE.md` "Statements"](LANGUAGE.md#statements)): a loop's
  `next` clause may be a list `next (e1, e2, ...)` of two or more items,
  which run in order at the end of each iteration of a `while`, `do` or
  range `for` loop, also after `continue`. `(x)` and `(x,)` stay one
  expression, and a trailing comma is ignored. Each item is checked as a
  `next` clause of its own, so it may be one assignment (`next (i += 1, j
  -= 1)`) but not a chain or a list, and `_ = x` discards `x`. The items
  are Cpp1 statements, never a Cpp1 comma operator, which an overloaded
  `operator,` could take over: a `while` runs them in a lambda
  `[&]{ e1; e2; }()` in the Cpp1 `for` increment, a `do` in the lambda
  before its condition, and a range `for` as statements after the body.
  Without the experiment a list is `next-clause-list`. Touches
  `src/statement_parser.cpp` (`check_next`), `src/expression_parser.cpp`
  (`whole_list`), `src/cpp1_expression_renderer.cpp`
  (`render_cpp1_expression_items`) and `src/lowering.cpp`
  (`render_next_items`).
- [`invalidated-view`](experiments/invalidated-view.md) (none): a typed check
  (`check_invalidated_view`), a flow analysis of each function body in each
  instantiation that follows borrows, values whose points-to set names
  another object (level 0) or what it owns (levels 1 and deeper). A use of
  one after the end of that object's scope, a non-const use of an owner it
  refers into (a non-const member call, an assignment, an `inout`, `out` or
  `move` argument) or an explicit `move` of it is `invalidated-view` on
  every path and `maybe-invalidated-view` on some; a change to the range of
  an enclosing `for` loop is `range-invalidated`. A `forward` argument,
  and a call whose body, summarized (a Cpp1 function's from Clang's AST,
  standard library included), changes no owner a borrow refers into in
  structure, as `v[i]`, do not invalidate; a summary names the members it changes, unions a virtual
  function's overriders when the program defines them all, and records
  the borrows the function stores. Holders, objects with borrows among
  their parts (a member of a local, a container of views, a closure), are
  followed, as are changes through a pointer to an owner. Types are owners or borrows by a
  borrow rule, else an attribute (Clang's implicit standard-library
  `gsl::Owner`/`gsl::Pointer` included), else their shape (P1179); the
  binder reads the attributes `gsl::lifetime_const`,
  `cpp2::lifetime_const("addresses")`, `cpp2::invalidates`,
  `cpp2::result(...)` and `cpp2::value`, which it registers with Clang, and
  `-borrow-rules=file` attaches them by name (`invalid-borrow-rules`),
  after `runtime/borrow-rules.txt`, the standard library's invalidation
  guarantees, which load unless `-no-default-borrow-rules`;
  `-strict-borrows` takes a Cpp1 function that nothing describes to return
  a borrow of its arguments, as P1179 does. Touches `src/invalidated_view.cpp`, `src/borrow_rules.cpp`,
  `src/clang/body_summary.cpp`, `src/clang/binder.cpp` (`marks_of`,
  `inferred_of`), `src/translator.cpp`
  and `runtime/cpp2borrow.h`.
- [`integer-narrowing`](experiments/integer-narrowing.md) ([`LANGUAGE.md` "Safety checks"](LANGUAGE.md#safety-checks)):
  `narrowing-assignment`, which rejects a floating-point value converted
  implicitly to an integer by default, also rejects an integer converted
  implicitly to a type that cannot hold all of its type's values (narrower
  of the same signedness, signed to unsigned, or unsigned to a signed type
  that is not wider), unless it is a constant that the type holds: on a
  Cpp2 line, the value of an assignment's right side, an argument (also
  through UFCS, of a Cpp1 function), a return, or a compound assignment's
  result, `c += 1` for `c: i8`. These are the conversions a braced
  initialization rejects. The binder records each implicit conversion that
  can lose a value with its source and target types
  (`binding_source::conversion`, `facts::narrowing`), not one that is part
  of an explicit cast, an element of a braced initialization or an operand
  of an operator other than `=`, whose usual arithmetic conversions are not
  a value's conversion to where it is stored; the typed check
  `operand-types` reports an integer source only with the experiment. With
  `checked-arithmetic`, an arithmetic or shift compound assignment of two
  integers is a `checked_*_assign` helper, which decides its store, and is
  not reported.
  Touches `src/clang/binder.cpp`, `src/clang/clang_facts.cpp`,
  `src/facts.hpp` and `src/check/operand_types.cpp`.

## Part of the default language

These experiments are the default language, or a default rule covers them;
each page records the design.

- [`contract-uses-never-move`](experiments/contract-uses-never-move.md):
  a mention in an `assert` statement is a use that is never moved.
- [`forward-return-bare-names`](experiments/forward-return-bare-names.md):
  a default rule covers it: a `-> forward` return may not refer
  into a local or an `in`, `copy` or `move` parameter through member accesses, subscripts,
  calls, postfix operators, `as` casts or `move` and `forward`, up to a postfix `*`.
- [`reject-postfix-star-template-arguments`](experiments/reject-postfix-star-template-arguments.md):
  a template argument ending in a postfix `*`, such as `std::vector<Foo*>`, is an error.
- [`cpp2-requires-parameters`](experiments/cpp2-requires-parameters.md):
  requires-expression parameters use Cpp2 syntax, `requires (inout a: T) { ... }`.
