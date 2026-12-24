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
- Language server: the same flag in the `initialize` request's
  `initializationOptions: {"flags": ["-experiment=name", ...]}` applies to
  every document of the session. An unknown name fails `initialize` with
  `Invalid params`.
- An experiment that builds on another, such as `typed-throws` on `try-operator`,
  enables it. Experiments are independent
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
and dropping the `.experiment` of its registry entries, state the rule
in `LANGUAGE.md` and move its page to `docs/language/`; its name is then an
unknown experiment. Either way, move or delete its tests: an adopted
experiment's ports go to the `tests/ports/` directory of their topic and its
`[experiments]` unit tests lose that tag and the `experiment_` file prefix.
With no experiments left the table is `std::array<experiment, 0>{}`.

## Current experiments

Each name links to a page that explains the experiment with an example; the
entry here is the reference for its exact rules and implementation.

- [`owning-last-use`](experiments/owning-last-use.md) ([`LANGUAGE.md` "Moves and last use"](LANGUAGE.md#moves-and-last-use)):
  a last use that a local used later may refer to moves only when the
  local's type owns its data, which the runtime's `cpp2::impl::owner`
  decides for a type the translator does not know; by default a class that
  `owner` does not know, as an unspecialized Cpp1 class, owns its data.
  The experiment wraps each holder as `cpp2::impl::known_owner<...>`, so
  such a class may refer and the name stays unmoved; with Clang, where
  such a class may refer, the default reports `unknown-holder-last-use`
  instead, which the experiment never does. A move-only value kept
  unmoved then fails a static assertion (`move-only-held`,
  `move-argument-held`) until it is written `move x`. Touches `src/cpp1_expression_renderer.cpp`
  (`last_use_text`), `src/lowering.cpp` (`owned_data_list`, which lists
  every type's data under the experiment) and `runtime/cpp2util.h`
  (`known_owner`).
- [`defer`](experiments/defer.md) (none): `defer statement;` or `defer { ... }` runs its body when the
  enclosing block exits, by falling off its end, a jump or an exception, in
  reverse order of registration. It lowers to a `cpp2::finally` guard holding
  a `[&]` lambda. A body that returns, or breaks or continues out of itself,
  is `defer-control-flow`; a `defer` outside a function body is `defer-scope`;
  while enabled, a local cannot be named `defer` (`defer-name`). Without the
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
- [`trait`](experiments/trait.md) (none): metafunctions `@trait` and `@impl`, modeled on
  Rust's traits. A `@trait` type at namespace scope declares functions of `this`,
  of `inout this`, or without `this` (`make: () -> Self;`), may provide their bodies, may have associated types (`Item: type;`,
  or `Item: Show;` with a trait or concept as the bound), may require other
  traits (`this: Named;`), and may be generic (`Into: @trait <T> type`). A type implements it only by `@impl<Trait>`, with its members
  and the provided functions it does not declare, or by a namespace-scope
  `X: @impl<Trait, Type> type = { f: (x: Type, ...) = ...; }`, whose functions
  take the instance first. Each implementation declares a function
  `__cpp2_implements` of the trait's archetype and the type, which overload
  resolution finds by argument-dependent lookup, so an implementation is in
  the namespace of the trait or of the type. One that is a template,
  `@impl<Print, T> <T: Show>`, declares a function template that deduces its
  parameters from the type. The function's last parameter,
  `cpp2::impl::implementation<"X">`, differs for each implementation, so that two
  for a type are ambiguous. It returns the
  `std::type_identity` of the type that has the implementation's members.
  All else is generated as Cpp2: the concept `Trait_implemented` asks for that
  function; the concept `Trait` asks also `Trait_calls<T>` whether `T` has the
  trait's functions; `Trait_calls` also
  calls them, that of an `@impl` from outside first; `Trait_types` names the types in the trait's
  signatures; `Trait_Item<T>` is the associated type `Item` of `T`, as which
  `I::Item` renders where the trait constrains `I`
  (`scope_model::associated_types`, `qualify_dependent_types`), and
  `Trait_types` and `dyn_Trait` are templates for the associated types; `Trait_defaults` holds the provided bodies, looked up where the
  trait is; `Trait_archetype` has exactly the trait's functions;
  `dyn_Trait` is a type-erased value, through an inner `@interface` and a model
  template; and the namespace `Trait_functions` has a function template for
  each trait function, which a call `x.f()` names where the trait is in scope
  (`scope_model::trait_functions`) and the type is not known to have a member
  `f`. The templates of a generic trait take its arguments after the
  implementing type, `Into_calls<T, int>`, and `ir.hpp`'s `trait_instance` is
  such a trait with its arguments. `__cpp2_implements` then returns the identity
  of a `std::tuple` of the implementation and `Trait_calls`, and `Trait_only<T>`
  finds the only one for `T` by an argument `Trait_any`, for which each
  implementation has an overload. A call on an object whose type a trait bounds
  is of the trait's function, with the bound's arguments, `into<int>`
  (`scope_model::bounding_trait`). `T::make()` renders as
  `Trait_functions::make<T>()` (`scope_model::static_trait_function`), and
  `Self` is an associated type without a trait
  (`associated_type::is_self`). A generic function of a trait is a member
  template of `Trait_calls` and `Trait_archetype`, and whether `T` has it is
  asked with the archetypes of its bounds, or `Trait_opaque`, for its template
  parameters. A declaration named like a generated one in the trait's scope is
  `trait-generated-name`.
  A namespace-scope function template whose template parameters are all
  traits gets a `static_assert` that instantiates it with the archetypes, so
  its body is checked against the trait. The checks are trailing Cpp1 text
  (`ir_declaration::trailing_cpp1`), emitted after every function definition,
  since Cpp2 has no namespace-scope `static_assert`. A trait used as a
  type, or within one, of an object, parameter, return value or type alias is
  `trait-as-type`. Touches `src/trait_metafunction.cpp`, `src/reflection.cpp`,
  `src/parser.cpp` (`Item: type;`), `src/scope_model.cpp`, `src/member_calls.cpp`,
  `src/piece_graph.cpp` (`index_implementations`) and `src/cpp1_expression_renderer.cpp`.
- [`try-operator`](experiments/try-operator.md) (none): a postfix `e?` unwraps a `std::expected` or
  `std::optional` and returns `cpp2::try_failure(e)` (`std::unexpected` of
  the error, or `std::nullopt`) from the enclosing function when there is no
  value. Each operand is hoisted into `auto&& __cpp2_try_N =
  cpp2::try_hold(e); if (!N) { return ...; }` before its statement, on the same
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
- [`typed-throws`](experiments/typed-throws.md) (none; builds on `try-operator`):
  `f: () throws(E) -> T` returns a `std::expected<T, E>`, `throw(e);` in its
  body returns the error, and `f()?` passes it on. The parser gives the
  function that return type (`apply_error_type`), so every later stage reads
  the type the function has (with named return values, a `std::expected` of
  the generated struct), makes `throw(e);` a `return_statement` with
  `is_failure`, and ends a body without a value with `return ();`. It lowers
  to `return cpp2::try_error(e);`, a `std::unexpected` of the error, from
  `runtime/cpp2try.h`, after dismissing the postconditions, and the analyses
  walk it as leaving by `function_exit::error`, as they do a `?`. A function
  type may declare `throws(E)` too. `throw(e);` in a `try` block is `typed-throws-try`, and
  a signature that cannot return a `std::expected` is
  `typed-throws-signature`. A typed check reports a statement whose value is
  a `std::expected` (`typed-throws-ignored`) and a returned `std::expected` or
  `std::unexpected` that is not the function's value (`typed-throws-return`).
  Without the experiment, `throws(E)` is `experiment-form`. Touches
  `src/parser.cpp`, `src/statement_parser.cpp`, `src/type_model.cpp`,
  `src/lowering.cpp`, `src/emitter.cpp`, `src/flow/dataflow.hpp`,
  `src/pretty_print.cpp`, `src/typed_throws.cpp` and
  `src/check/runner.cpp`.
- [`checked-noexcept`](experiments/checked-noexcept.md) (none): `noexcept`
  after a function's or function type's parameters declares that no exception
  leaves it, and is emitted as Cpp1's `noexcept`. Each expression in the body
  that may throw by the rule of C++'s `noexcept` operator, and is not in a
  `try` with a `catch (_)`, is `noexcept-throws`. The emitter lists the
  functions (`lowered_file::declared_noexcept`), and after a parse
  `report_declared_noexcept` reads their bodies, with Sema's answer for each
  callee; a runtime function is read in its instantiation rather than judged
  by its declaration, a lambda that lowering writes is read in place, and a
  contract's report of a violation is skipped. `noexcept(c)` is
  `noexcept-condition`. With `-translate-only` the body is not checked.
  Without the experiment, `noexcept` is `experiment-form`. Touches
  `src/parser.cpp`, `src/type_model.cpp`, `src/lowering.cpp`,
  `src/cpp1_type_renderer.cpp`, `src/emitter.cpp`,
  `src/clang/declared_noexcept.cpp` and `src/clang/diag.cpp`.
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
  `@newtype<i32>` widens. Touches `src/metafunctions/distinct_types.cpp`
  (`apply_newtype`, `apply_unit`, no converting assignment in
  `generate_value_set`), `src/emitter.cpp`
  (the include), `include/cppfrontier/ir.hpp`
  (`ir_declaration::generates_no_assignment`) and `runtime/cpp2util.h`.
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
  Touches `src/metafunctions/delegate.cpp`.
- [`linear`](experiments/linear.md) (none): `@linear`, or `@linear<"message">` with a message for a value
  that is not consumed, rejects a copy `operator=` (`linear-copy`),
  generates a missing memberwise move constructor and move assignment,
  deletes the copy functions, and gives a type that writes no constructor a
  defaulted default constructor; it cannot follow a metafunction that
  generates the copy functions or leaves them to Cpp1, such as `@value` or
  `@struct`, nor such a one follow it (`metafunction-combination`). The typed check
  [`use-after-move`](language/use-after-move.md)
  then follows each value of a `@linear` type of this translation unit,
  also with `-no-use-after-move`, and reports it as an error: a local, binding or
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
  let-else name or condition binding, which refers into its value, which does not move it,
  is `linear-not-consumed`; an
  `inout` or `out` parameter instead must not be left moved from. A second
  consumption is `linear-consumed-twice`, and so is consuming a capture
  `c$` in a function expression's body, which each call sees; a path
  ending in `throw` is not checked. Touches `src/metafunctions/type_rules.cpp` (`apply_linear`) and `src/use_after_move.cpp`.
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
  that does not own its values, is an element of its range; a call whose
  result refers into what an operand owns, as `v.front()`, is an element of
  that operand; and a use of a name an inspect alternative binds is a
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
  Touches `src/metafunctions/interfaces.cpp` (`apply_interface`).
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
  the experiment, `|` or `&` as a type operator is `type-operator-experiment`,
  and in a template argument they stay Cpp1 operators. Not covered: operators in
  expressions (`x is (A | B)`, `as` targets), where `|` and `&` keep their
  meaning. Code a metafunction generates is parsed with the same
  experiments, so its members may have union types, as may the type of an
  `@impl<Trait, Type>`. Touches
  `src/type_model.cpp` (`union_type`, `intersection_type`,
  `type_parse_options`), the parser (`type_end`, `syntax_type`,
  `template_parameters`, type aliases), `ast.hpp`
  (`template_parameter::constraint`), `src/cpp1_type_renderer.cpp`,
  `src/constraint_checker.cpp` and `src/lowering.cpp`.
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
  `-checked-arithmetic`, an arithmetic or shift compound assignment of two
  integers is a `checked_*_assign` helper, which decides its store, and is
  not reported.
  Touches `src/clang/binder.cpp`, `src/clang/clang_facts.cpp`,
  `src/facts.hpp` and `src/check/operand_types.cpp`.

