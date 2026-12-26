# Differences from upstream cppfront

cppfrontier is an independent Cpp2-to-Cpp1 translator. This page lists every
known way it behaves differently from upstream cppfront (compared against
upstream commit `66eb614`).

The default language follows the Cpp2 documentation (upstream's `docs/cpp2`).
Where the documentation is silent, cppfrontier follows upstream unless its own
rule is materially simpler or more consistent, follows the documentation where
upstream does not, or keeps the generated Cpp1 standard C++
([design principles](../README.md#design-principles); the rules are in
[LANGUAGE.md](LANGUAGE.md)). Generated Cpp1 has upstream's
semantics, except where listed below, but it is not byte-for-byte identical to
upstream's output. [UPSTREAM_AUDIT.md](UPSTREAM_AUDIT.md) records the upstream
source, the evidence and the tests for each item.

Three constructs compile under both and are easy to miss: an
operator after the value of an `is` test, `x is 1 && y is 2`; a `for` range in
parentheses, `for (v) do`; and a `next` clause that names an object the loop
parameter hides, `for v next i++ do (copy i)`. With `-upstream-warnings`,
which is off by default, each is an `upstream-meaning` warning that says both
meanings (`upstream_warnings` port). Entries below name other programs that
both accept and that give another result here.

Upstream issue numbers (`#1436`) refer to the cppfront issue tracker.

## Accepted where upstream rejects or miscompiles

### Templates and dependent names

- The `type` marker, which upstream does not accept, works wherever a type-id
  may appear: a template argument, `sizeof(type T::x)`, `x as type T::x`, `:type T::x = v`,
  `(type T::x)()` and declared or parameter types all lower to
  `typename T::x`. It also works before a `decltype` scope,
  `std::tuple<type decltype(Ts())::value_type...>`, which upstream does not
  parse as a type. `type` alone after `is` or `as`, `x is type`, is
  `bare-type-marker`; upstream emits `is<type>(x)`, which does not compile
  (`type_marker_sizeof`, `type_marker_decltype_scope` and
  `bare_type_marker_error` ports).
- An argument of `sizeof`, `alignof` or `typeid` that begins with `*` or
  `const` is a Cpp2 type-id, `sizeof(*int)` or `alignof(const T)`; upstream
  reads the `*` as a prefix dereference and rejects it (`sizeof_pointer_type`
  port).
- In type positions, `typename` (and `template` before a later templated
  component) is added to a qualified name that begins with an enclosing
  template type parameter, with an alias of a dependent type (`A: type == T;`
  then `A::x`), with a nested type of an enclosing template (`nest::deep` in
  `outer<T>`), or with a scope whose template arguments name one
  (`std::vector<T>::size_type`), and to a member of a `decltype(e)` scope.
  Upstream omits them. Template arguments still need the `type` marker,
  except a type nested in a type of an enclosing template
  (`std::vector<nest::deep>` in `outer<T>`) and a name of a dependent scope
  that lookup finds to be a type (`std::vector<traits<T>::value_type>` for
  a Cpp2 type template `traits`); in an expression, a qualified
  name that lookup finds to be a type of a dependent scope, as
  `nest::deep()` or `sizeof(nest::deep)`, lowers with `typename`
  (`nested_type_template_argument` port) (`dependent_local_type` and
  `nested_type_in_template_argument` ports).
- In a template, an unqualified name of a data member or function of a
  Cpp2 base is `this->name`, or `Base::name` for a static one, as Cpp1 does
  not look into a dependent base, so
  it hides a namespace's name as a base that is not dependent does, and a
  member template called with template arguments is `this->template f<1>()`;
  upstream emits the bare name, which does not compile or names the
  namespace's (`dependent_base_members`, `template_base_member_templates` ports).
  A nested type or type alias of such a base, used unqualified where lookup
  finds no other declaration, is
  `typename b<T>::vt`; upstream emits `vt`, which does not compile
  (`dependent_base_nested_types`, `dependent_base_nested_type_uses` and
  `dependent_base_type_expressions` ports) (`dependent_base_member_hides_global`
  and `dependent_base_nested_type` ports).
- A member template defined out of line, whose head precedes the qualified
  name, names an enclosing type's type alias there by its value,
  `template<T N> auto tpl<T>::at()` for `at: <N: count>` with
  `count: type == T`, and a nested type qualified, `template<plain::item I>`;
  upstream emits `template<count N>`, which does not compile
  (`member_type_template_heads` port) (`member_template_head_alias` port).
- A type template nested in a type whose `requires` clause names a member
  of an enclosing type, `inner: <N: int> type requires (N > lim)`, has its
  member functions defined in its class: out of line the clause precedes
  the qualified name and cannot see `lim`, and a qualified copy is a
  different constraint. Upstream defines them out of line, which does not
  compile (`nested_template_requires_member` port)
  (`nested_template_requires_static` port).
- A function expression's parameter and return types mark dependent names
  as its enclosing declarations' do, `inner::deep` in `outer<T>`, a
  dependent member alias `A::value_type` and a local one declared before it
  (`function_expression_dependent_types` port); upstream emits them bare
  (`function_expression_dependent_parameter` port).
- The value of a type alias marks dependent names as other type positions do:
  `a: <H> type == H::rebind<int>;` is
  `using a = typename H::template rebind<int>;`, where upstream emits
  `H::rebind<int>` (`alias_value_dependent_template` port).
- The type of an unnamed object (`:C::value_type = ()`) and the type in `as`,
  `is` and an `inspect` result are type positions, so dependent names get
  `typename`/`template`; upstream emits `C::value_type{}`, which does not
  compile. A members-only call `h..get<4>()` lowers to `h.template get<4>()`,
  where upstream emits `h.get<4>()` (`unnamed_object_dependent_type` and
  `member_only_call_dependent_template` ports).
- A parameter type that mentions only a non-type template parameter, such as
  `_: std::integral_constant<int, N>` or `_: std::index_sequence<Is...>`, is
  dependent and lowers to `T const&`, so it is deduced. Upstream emits
  `cpp2::impl::in<...>`, a non-deduced context, so the call does not compile
  (#595) (`deduced_value_parameter` port).
- A parameter whose type is a constrained type parameter, `x: T` in
  `<T: std::floating_point>`, lowers to `T const&` as for an unconstrained
  one, so it is deduced. Upstream emits `cpp2::impl::in<T>`, a non-deduced
  context, so `f(2.5)` does not compile, and the assignment generated from
  `operator=: <T: std::floating_point> (out this, x: T)` is never taken:
  beside a written `operator=: (inout this, x: int)`, `w = 2.5` assigns
  through the generated one, where upstream converts `2.5` to `int` for the
  written one (`converting_assignment_overloads` port)
  (`deduced_constrained_parameter` and `generated_assignment_constrained`
  ports).
- A template parameter's constraint may name the parameter itself or a later
  one, `<T: std::totally_ordered_with<T>>` or
  `<A: std::equality_comparable_with<B>, B>`; it becomes a `requires` clause.
  Upstream writes it in the template head, before the name is declared, so the
  Cpp1 does not compile (`constraint_names_parameter_itself` and
  `constraint_names_parameter` ports).
- Pack indexing `xs...[0]` and `Ts...[0]` passes through as C++26 pack
  indexing and is not bounds-checked. Upstream does not parse `Ts...[0]` as a
  return type and wraps `xs...[0]` in `CPP2_ASSERT_IN_BOUNDS_LITERAL`, which
  does not compile. GCC 15 cannot mangle a pack index in a function's
  signature ("sorry, unimplemented: mangling type pack index"), so a
  function template returning `Ts...[0]` is written `-> _`
  (`pack_index_expression` port).
- A constrained parameter `x: _ is C<>` is `C<> auto const& x`, and a pack
  `xs...: _ is C` is `C auto const& ...xs`. Upstream emits
  `C<CPP2_TYPEOF(x), >` and an unexpanded pack
  (`constrained_parameter_empty_arguments` and `constrained_parameter_pack`
  ports).
- A pointer to a deduced type keeps its pointer: `p: *_ is C` is
  `C auto* const& p`, where upstream emits `auto const& p`
  (`constrained_pointee` port).
- A converting constructor taking a pack of the enclosing class template,
  `operator=: (out this, args...: Ts)` in `record: <Ts...> type`, lowers to
  `record(Ts const& ...args)`, as upstream, so class template argument
  deduction sees it, and its generated assignment to
  `operator=(auto const& ...args)` constrained by
  `(std::is_convertible_v<CPP2_TYPEOF(args), std::add_const_t<Ts>&> && ...)`.
  Upstream emits `operator=(Ts const& ...)`, which Cpp1 rejects for a pack
  whose length is not one (`class_pack_constructor` port).
- Another member function's pack of an enclosing class template's pack,
  `call: (virtual this, args...: Args)` in `<R, Args...> type` or a type
  nested in it, is `cpp2::impl::in<Args> ...args`, so it can be virtual, and
  an override that names the elements, `call: (override this, a: int)`, has
  its signature. Upstream emits
  `auto const& ...args`, a member template, which cannot
  (`class_pack_virtual_function` port).
- A typed pack whose type names a template parameter that is not a pack,
  `f: <T> (x: T, xs...: T)`, or a pack only inside an expansion,
  `xs...: std::tuple<Ts...>`, is `auto const& ...xs` constrained by
  conversion to its type, as for `xs...: int`, so it deduces no template
  parameter. Upstream emits
  `T const& ...xs`, which Cpp1 rejects (`pack_of_scalar_parameter_type` port).
- In a function template, a function type's `in` parameter that names a
  template parameter is `T const&` in every type written there, a local's,
  an unnamed object's, a local alias or a template argument, as the
  template's own parameters are, so `g: *(y: T) -> T = id<T>&` converts. A
  function expression written there passes its own such parameters the same
  way, so `:(y: T) -> T = y` converts too. Upstream emits
  `cpp2::impl::in<T>`, which `id<T>&` does not convert to
  (`function_pointer_of_template_function` port).
- A function type's unnamed parameter is only its type,
  `std::function<void(cpp2::impl::in<int>)>` for `std::function<(_: int) -> void>`.
  Upstream writes `[[maybe_unused]] cpp2::impl::in<int> unnamed_param_1`,
  which Clang rejects in a template argument.
- A function type's parameter may be a pack, `std::function<(xs...: Ts) ->
  int>`, which is `std::function<int(Ts const& ...xs)>`; upstream emits
  `auto const&...`, which does not compile (`function_type_pack` port).
- `move xs...` moves each element of a pack, `std::move(xs)...` (with the
  last-use wrapper inside, `std::move(CPP2_FORWARD(xs))...`); upstream emits
  `std::move(cpp2::move(xs)...)`, which does not compile for two or more
  elements (`move_pack` port).
- A pack of bases, `this: Ts...`, is a Cpp1 base pack expansion. Its
  initializer `= ()` is `Ts{}...`, `Ts... = ts...;` in a constructor is
  `Ts{ts}...`, and an assignment, written or generated, is the fold
  `(Ts::operator=(v), ...)`; @hashable combines each base's hash. A pack
  using-declaration in a type, `using Ts::operator()...;`, declares the
  member of each base (`pack_using_declaration` port). Upstream parses
  neither a pack base nor a pack using-declaration (`pack_of_bases` port).
- The named-return struct of a function template carries the function's
  template head (`template<typename X> struct g_ret`, returned as `g_ret<X>`),
  where upstream asserts, and so does a single named return's alias
  (`template<typename T> using f_ret = T;`), which upstream declares outside
  it, so a type naming `T` does not compile. Operators get valid names such as
  `operator_subscript_ret`, where upstream declares a single named return's
  alias as `operator[]_ret` (`template_multiple_returns`,
  `template_named_return` and `operator_named_return` ports).
- `<T = int>` means `<T: type = int>`; upstream accepts only the latter. A
  trailing comma in template arguments, `std::vector<int,>`, is dropped as in
  other lists; upstream rejects it (`type_parameter_default_short` and
  `template_argument_trailing_comma` ports).
- A type parameter's default is read as a type, so `*int` there is a pointer
  type; upstream reads it as a prefix dereference
  (`type_parameter_default_pointer` port).
- Inside a template argument list, an `=` after `: type` belongs to the typed
  value, so `std::integral_constant<int, :int = 0>()` parses in an expression
  too (#790; upstream parses it only in a type), and so does a `,` in the typed
  value's type, `f<:std::array<int, 3> = (1, 2, 3)>()`
  (`typed_value_template_argument` and
  `typed_value_with_commas_template_argument` ports).
- A call without arguments as the argument of a Cpp2 template's value
  parameter, `h<pt()>` for `h: <V: pt> type`, is parenthesized, `h<(pt())>`;
  upstream emits `h<pt()>`, a function type, which Cpp1 rejects
  (`call_as_template_argument` port).
- In a type, a template argument may hold a shift, as in
  `x: std::array<int, 1 << 3> = ();` and the unnamed object
  `u := :std::array<int, 1 << 3> = ();`; upstream rejects both
  (`shift_in_template_argument` port).
- A parameter with a deduced default, `y := 2`, also `x: *_ = g&` and
  `copy y: const _ = 2`, gets a defaulted template
  parameter (`template<typename __cpp2_type_y = std::remove_cvref_t<decltype(2)>>`,
  the pointee type for `*_`)
  so the argument can be omitted, and so does a typed `forward` parameter,
  `forward s: std::string = "c"`, with its declared type as the default. Upstream
  emits `auto const& y = 2` and `auto&& s = "c"`, from which Cpp1 cannot deduce
  when the argument is omitted. A function expression default,
  `f := :(x) = x;`, is the value `__cpp2_type_f{}` of its closure type, and
  one that captures is `deduced-default-capture` (`deduced_default_argument` and
  `forward_default_argument` ports).
- A generic `out` parameter, `out x: _`, takes `cpp2::impl::out<T> x_` with an
  invented template parameter `T`, so `f<int>(out r)` gives `x` the type
  `int`; upstream emits `auto x_`, which the explicit argument makes an `int`
  that the caller's `cpp2::impl::out<int>` does not convert to
  (`generic_out_explicit_argument` port).
- A type template's constructor with a typed `forward` parameter naming the
  type's template parameters, `operator=: (out this, forward x: T)`, lowers to
  a constrained `auto&& x` and gets the deduction guide
  `template<typename T> explicit box(T const& x) -> box<T>;`, so
  `b: box = (s);` deduces `T` from an lvalue or an rvalue, unless a Cpp1
  line declares a deduction guide for the type, `box(T) -> box<T>;`, which
  would be ambiguous with it. A parameter beside it that is `auto` in the
  constructor, `y: _`, `ys...: _` or a typed pack `ys...: int`, deduces a
  template parameter of the guide's own,
  `template<typename T, typename __cpp2_guide_y> explicit box(T const& x, __cpp2_guide_y const& y) -> box<T>;`.
  A guide that could not deduce a template
  parameter without a default, such as the one for omitting a defaulted
  `forward x: T = T()`, is left out. Upstream emits `T&& x`, which deduces only
  from an rvalue and binds no lvalue (`forward_constructor_deduction` port).

### Declaration order

- A type whose template parameter defaults name a Cpp2 type is
  forward-declared without them, then again with them after all type forward
  declarations, so `holder: <T, A: type = alloc<T>> type` works before
  `alloc`. One whose defaults name a function, `<W: int = width()>`, or
  need a Cpp2 type complete, `<N: int = Z::k>` or `sizeof(Z)`, is
  declared with its definition, after that function's or type's. A member template whose
  defaults name a later nested type is defined after it. Upstream emits the
  defaults on the first forward declaration, where `alloc` is not yet
  declared, and members in source order (`template_default_later_type` port).
- Concepts are declared before the type forward declarations, so
  `boxed: <T> type requires hashable<T>` compiles. Upstream forward-declares
  the type with its constraint before the concept (#1388). A concept that
  names a member of a Cpp2 type, `Z::k`, is defined after that type, where
  upstream emits it before every type definition (`type_requires_concept` port).
- A namespace-scope function is declared where it appears, or ahead of its
  first user, after what its signature names, so a function constrained by
  a later concept compiles. Upstream declares every function among the type
  definitions in source order. A `using ::xf` inside an earlier namespace is
  emitted after the declaration of `xf` (#1213)
  (`function_requires_later_concept` and `using_later_function` ports).
- Declarations that need each other in a cycle no order meets, as two
  constants each defined from the other, are rejected, naming the cycle
  (`declaration_cycle_error` port), as are a type and its nested types whose data
  members hold each other or the type itself whole (`self_holding_type_error`
  port). Upstream emits them in source order, which the Cpp1 compiler
  rejects. A type held only through a template of Cpp1 code,
  `lib::vec<X>`, is ordered first where it can be and is never such a cycle
  (`held_through_cpp1_template` port).
- A namespace-scope constant or object named by an earlier signature or member
  initializer is declared ahead of that use. Upstream emits it in source
  order, so the use does not compile (`signature_names_later_constant` port).
- A `==` function that a signature, data member type or constant evaluates,
  as `g: (x: std::array<int, k()>)` does `k: () -> int == 3;`, also
  through UFCS as `3.sq()` (`ufcs_constexpr_order` port), is defined
  ahead of that use, with the later constants it names, whether it is
  declared before or after it (`constexpr_function_order` port). Upstream
  declares it in source order and defines it after the types, so the use does
  not compile (`signature_calls_later_function` port).
- A function with a deduced return type may be called, and a `==` function
  evaluated in a function body, before its definition
  (`constexpr_later_in_body` port); upstream defines the caller first, which
  does not compile (`deduced_return_later_function` port).
- A namespace-scope constant that evaluates a `==` member function defined
  after the types, as one that names a later type is, or a type-scope
  constant defined after them, is defined after it, before or after it in
  the source (`constant_late_definitions` port); upstream emits the constant
  with the types, where it does not compile (`constant_of_constexpr_member`
  port).
- A namespace function whose signature, or object whose type, names such a
  constant or member, as an array bound or template argument, is declared at
  its definition, after it (`constant_late_signatures` port); upstream
  declares it with the types, where it does not compile
  (`signature_calls_constexpr_member` port).
- A using-directive may precede the namespace it names, which is declared
  first; upstream emits the directive before any declaration of it. One
  that names a namespace alias or a namespace a Cpp1 line may declare
  applies from where it appears; upstream emits it at the top of its
  namespace, before the alias or the Cpp1 line (`using_later_namespace` and
  `using_namespace_alias` ports).
- A using-declaration of a type, alias or constant moves ahead of an earlier
  member of its namespace that names it, after what it names; upstream emits
  it at the top of each block of its namespace, before a later Cpp2
  namespace that it names is declared (`using_declaration_earlier_use` port).
  So does one of a Cpp2 function whose functions are all declared ahead of
  the type definitions; upstream emits it in place, after an earlier
  constant, data member or array bound that calls it
  (`using_function_earlier_use` port) (`using_later_type` port).
- A `==` (constexpr) function that names no Cpp2 type declared after it and no
  later function is defined at its source position, so a file-scope Cpp1 `static_assert` after
  it can call it (#1074) (`static_assert_constexpr_function` port).
- A type-scope alias whose type names its enclosing class template, bare
  (`zero: w == (T());`) or nested in another template, is defined as
  `w<T> w<T>::zero`; upstream emits `w w<T>::zero`, which does not compile, so
  a templated `@enum` works here (`alias_of_enclosing_template` port).
- A type-scope object alias is a `static constexpr` member defined in the
  class, so later members can use it in constant expressions, such as an array
  bound (#1221). An alias whose type names its enclosing type or one of its nested
  types, or whose value names one of these or a member function of one, is
  defined after the type, as upstream defines every typed alias; it also works in
  nested and templated types, where upstream reports an alpha limitation, and
  a deduced alias `w :== 7` is `static constexpr auto`, where upstream emits a
  `static const auto` declaration that does not compile. Such an alias, an
  `@enum`'s enumerators among them, is defined right after its outermost type
  when it can be, so a constant after the type, `k: color == color::blue;`,
  can evaluate it, and so are the type's constexpr functions that read it
  (`constexpr_member_reads_constant` port); upstream defines it, and the
  type's constexpr functions, after every type, where no constant can
  (`member_constant_array_bound`, `member_deduced_constant` and
  `enumerator_constant` ports).
- A data member may hold a nested type defined after it (`a: inner = ();`
  before `inner: type`), and a nested type may derive from or hold its
  enclosing type, being defined after it (`struct expr::lit : public expr`);
  upstream emits nested types in source order and in place
  (`nested_type_derives_enclosing` and `member_holds_later_nested_type` ports).
- A member function's signature, a type alias or a constant that names a
  later data member, `-> decltype(m)`, or a declaration that names a later
  member function, `-> decltype(h(1))`, is declared after it
  (`member_names_later_member_order` port); upstream emits members in source
  order, where the later member is not declared yet
  (`signature_names_later_member` port).
- A type that holds a later type whole, directly or as an argument of
  `std::optional`, `std::variant`, `std::expected`, `std::pair`,
  `std::tuple` or `std::array`, or of a type template of the program that
  holds that parameter whole, is defined after it, so `node` holding
  `std::variant<alt, rep>` works before `alt` and `rep`, which hold it
  through `std::shared_ptr` (`standard_holder_order`,
  `template_holder_order`, `expected_holder_order` ports); upstream defines
  types in source order (`optional_of_later_type` port).
- A `std::vector`, `std::list` or `std::forward_list` data member, also
  `const` or named through a type alias, initialized by `()` whose element type names a Cpp2 type that may not be
  defined yet, one declared after the holder's outermost type or, when the
  holder moves ahead of an earlier type, after that type, or one defined
  with the function definitions, and not enclosing
  the member, has no default member initializer (`std::vector<b> bs;`), so
  two types that hold each other in vectors compile: `{}` would name the
  container's constructor where `b` is incomplete, which the standard library
  forbids and Clang with libstdc++ rejects (`container_holder_cycle`,
  `body_late_type_through_result` ports); upstream emits `{}`.
- A file that begins with `module;` or a module declaration produces output
  that begins with `module;`, then the generated includes, the global module
  fragment, the module declaration and its imports (#1190, #1358).
- An object alias of a pointer type, `p: *const int == k&;`, puts
  `inline constexpr`, `constexpr` or `static constexpr` before the type.
  Upstream writes them after it, `int const* inline constexpr p`, which does
  not compile, and in a type declares `static const int const* p;`
  (`pointer_constant` port).

### Statements and expressions

- `(a, b) := value;` declares a local for each element of a tuple-like value
  ([language/destructuring.md](language/destructuring.md)). Upstream has no
  such declaration (`destructuring_declaration` port).
- An `inspect` alternative may destructure, `is T(a, _)` or `is (a, b)`,
  list patterns, `is A | B`, bind, `is T as c`, and have a guard, `if g`
  ([language/patterns.md](language/patterns.md)). Upstream accepts one type
  or value (`inspect_binding_and_guard` port).
- An `inspect` of an `@enum` value whose alternatives name every enumerator
  needs no `is _`, and a missing one is an error
  (`inspect_exhaustive_enum` port). Upstream always requires `is _`.
- A pattern test in an `if` or `while` condition may bind names,
  `if v is int as n { ... }`
  ([language/condition-bindings.md](language/condition-bindings.md)). They
  are read-only, as an alternative's are (`pattern-name-write`).
  Upstream rejects a mixed `is` and `as` (`condition_binding` port).
- `name := value as T else { ... }` declares the object `name`, as
  `name := value as T;` does, when `value is T` and
  otherwise runs a block that must leave
  ([language/let-else.md](language/let-else.md)). Upstream has no such
  declaration (`let_else_declaration` port).
- A `<<` in a template argument list, `f<1 << 2>()`, is a shift in the
  argument; upstream reads a comparison chain and rejects it
  (`shift_in_function_template_argument` port).
- The name before `::` finds only a namespace or a type, as in Cpp1, so a
  local `N` does not hide the namespace in `N::f()` or `x is N::C`. Upstream
  rejects `N::` when `N` names an object ("use 'N.' to refer to an object
  member") (`namespace_named_as_local` port).
- A comparison or `operator~` may be a non-member function, as any other
  operator may. Upstream requires `this` as their first parameter
  (`non_member_comparison` port).
- A type's operator without a `this` parameter, other than `operator()` and
  `operator[]`, is a friend defined in the type, so it may be a member of a
  type template or name the type's nested types
  ([LANGUAGE.md](LANGUAGE.md#types)). Upstream makes only `<<`, `>>` and a
  binary `+ - * / %` friends, declared in the type and defined after it,
  which does not compile in those cases, and other such operators `static`,
  which does not compile (`template_friend_operator` and
  `type_operator_without_this` ports).
- A type may declare `operator->*`, called by name, `p.operator->*(m)`, or
  by Cpp1 code ([LANGUAGE.md](LANGUAGE.md#functions-and-parameters)).
  Upstream rejects the declaration as an invalid statement
  (`member_pointer_operator` port).
- In a `requires` clause, `x.f()` calls a UFCS function object, or is a
  member call where none applies (`x.f<T>()`), and a function expression
  or an inspect expression is an error (`requires-member-calls` and `requires-function-expression-error`
  ports); upstream emits UFCS lambdas, which do not compile there. So is a
  function expression or an inspect expression in a template parameter's
  type, or in a templated function's parameter or return types
  (`template-signature-function-expression-error` port), where upstream's
  declaration and definition declare two templates, which make a call
  ambiguous. A
  support name or fundamental alias (`t.u8()`), `unique.new<T>()` and a
  qualified name (`t.N::f()`) are called as elsewhere, also in `decltype` in a
  type, where, rendered without lookup, a qualified name is a member call
  (`ufcs_member_call_contexts` port); upstream emits `t.u8()` and `t.N::f()`
  (`function_expression_in_signature_error` port).
- A constructor's leading statement may initialize a deduced `out`
  parameter, `operator=: (out this, out y) = { y = 5; a = y; }`, which is
  `auto y` there; upstream reads it in a member initializer before its prolog
  declares it, which does not compile (`deduced_out_in_constructor` port).
- `if consteval` and `if !consteval` lower to the C++23 statements
  (`if_consteval` port), and an `else if` after one is braced, since their
  else must be a compound statement; upstream emits `if (consteval)`, which
  does not compile.
- A comma fold casts to `void` each operand that does not give its value:
  every operand of a discarded fold, `_ = (f(xs), ...);`, which is
  `static_cast<void>((static_cast<void>(f(xs)), ...))`, and the first
  operand of a binary fold, `(static_cast<void>(f(xs)), ..., v)`, so no such
  operand is an unused value or a discarded `[[nodiscard]]` result; upstream
  emits `(f(xs), ..., v)`, and `static_cast<void>({ f(xs), ... })` for the
  discarded fold, which does not compile (`comma_fold_statement` port).
- An unnamed object `:T = v` may be an operand of an `if`, `while` or `do`
  condition without parentheses, `if b > :int = 0 { }`, as declarations.md
  allows in any expression; its `=` is its initializer
  (`condition_typed_values` port). Upstream rejects it.
- `return;` is accepted in a function declared `-> void`, as functions.md
  allows; upstream rejects it (`return_in_void_function` port).
- `decltype(x)` of a deferred local or an `out` parameter is its declared
  type, also in the signature or `requires` clause of a function expression
  and, for an `out` parameter, in its own function's signature. Upstream's is
  `T&` from `x.value()`, so `y: decltype(x) = 5;` does not compile, and it
  rejects the mention in a signature as a use before initialization
  (`decltype_of_deferred_local` and `decltype_of_uninitialized_local` ports).
- A `-> forward const T` member of an `in this` receiver returns
  `T const&`; upstream adds the receiver's `const` again, `int const const&`,
  which does not compile (`forward_const_member` port).
- `throw;` rethrows, as in Cpp1; upstream rejects it (`rethrow` port).
- A function body `= throw(x);` throws, for any result type; upstream emits
  `return throw(x);`, which does not compile in a function that returns a
  value, and rejects `f: (out x: int) = throw(1);` as not initializing `x`
  (`throw_function_body` port).
- A catch parameter may be `copy` or `inout`, `catch (inout e: E)`, but not
  `move` or `forward`; upstream requires `in` (`catch_inout` port).
- A loop or catch parameter that is a pack or has a default, and a block's
  statement parameter that is a pack, is `statement-parameter-pack`; upstream
  drops the default, and emits the `...`, which does not compile
  (`loop_parameter_default_error` and `block_parameter_pack_error` ports).
- Loops of one function may share a name, and a nested loop's name hides an
  enclosing loop's (`loop_label_reuse` port); upstream emits the same Cpp1
  labels twice, which does not compile (`loop_name_reuse` port).
- A `break` or `continue` naming the innermost loop is a Cpp1 `break` or
  `continue`. One from a nested loop sets a flag of its target loop, 1 to
  break it and 2 to continue it, and leaves each loop between with a Cpp1
  `break`, after which the flag is tested. No jump is a `goto`, so a `==`
  function with any of them is a constant expression (`constexpr_loops` and
  `constexpr_nested_jumps` ports); upstream emits a `goto` for every named
  jump (`constexpr_named_break` port).
- A function expression may have contracts, `:(x: int) pre(x > 0) = x;`, with
  or without a return type. A `$` in a postcondition that names a parameter
  is taken on entry to each call, in the message's interpolations and the
  group and flags too, and any other `$` is a capture of the function
  expression. Upstream reports that an unnamed function cannot have
  contracts (`function_expression_contract` port).
- A contract's group is a value expression, as contracts.md's
  `assert<group_c*>(c)`, and a postcondition's group and flags may hold `$`
  captures taken on entry, `post<groups[i$], enabled$>(c)`
  (`contract_group_expressions` port). A group that is not a name is
  evaluated once, after the flags (`contract_group_once` port). Upstream
  accepts only a name, `g` or `g<T>`, as the group and rejects a `$` in the
  group list (`contract_group_expression` port).
- A group named like a predefined group, `testing` or `bounds_safety`, is
  the program's own object of that name where one is in scope, and the
  `cpp2::` group elsewhere, also beside a namespace, type or function of
  that name (`contract_group_names` and `contract_group_other_names` ports); upstream always
  reports to the `cpp2::` group (`contract_group_named_testing` port).
- A function expression may have a single named return value,
  `:(x: int) -> (r: int) = { r = x; }`, as a named function may
  (`function_expression_returns` port); upstream rejects every named return
  there, reporting that it "currently cannot return multiple values"
  (`function_expression_named_return` port).
- `inspect` is accepted as a declaration initializer, an `=` function body
  (`f: (o) -> std::string = inspect o -> std::string { ... };`) and an
  alternative value, where upstream reports that only inspect expressions are
  supported (`inspect_initializer` and `inspect_function_body` ports).
- The subject of `inspect constexpr` is a constexpr copy, so a literal, a
  template parameter's value or a local constant may be inspected
  (`inspect_constexpr` port); upstream binds a constexpr reference, which is
  a constant expression only for an object of static storage duration
  (`inspect_constexpr_literal` port).
- The temporaries an `inspect` subject creates live until the
  full-expression holding the `inspect` ends, so a subject that refers into
  one, `inspect make().get() -> T`, is alive in the alternatives
  (`inspect_subject_temporary` port); upstream binds the subject to a
  reference inside its lambda, where the temporary is destroyed before the
  alternatives are tested (`inspect_temporary_subject` port).
- An `inspect` alternative whose value is a list, `is 1 = (a, b);` or
  `is _ = ();`, initializes the result type, `T{a, b}` or `T{}`; upstream emits
  the comma operator (`inspect_list_value` port).
- An `inspect` alternative's value initializes the result type as
  `:T = value` does, `T{value}` or `cpp2::impl::braced<T>(value)` (see
  "Initialization"), so the explicit constructor of a type written in Cpp2 is
  called and narrowing is rejected, and a value that does not initialize it is a
  compile error (a `static_assert`). Only an alternative whose pattern
  cannot match the subject's type is left out in generic code, with its
  guard. Upstream tests `std::is_convertible_v`, which rejects a prvalue of a type that cannot be moved, and returns
  `T{}`, which needs a default constructor, for an alternative whose value
  fails it (`inspect_no_default_constructor` and
  `inspect_narrowing_error` ports).
- In an `inspect` alternative whose value is a function expression with an
  expression body, `is 1 = :(a) = a;`, the `;` ends the alternative too;
  upstream reads the next alternative as part of the function expression
  (`inspect_function_expression_value` port).
- An `inspect` alternative whose value holds a function expression that may
  capture or a for-comprehension, also in a string interpolation, has no
  `static_assert`, since a requires-expression cannot hold a lambda that
  captures; its initialization of the result type still rejects an invalid
  value. Upstream puts the value in `requires{...}`, which GCC rejects
  outside a template and Clang rejects everywhere (`inspect_capturing_value`
  port).
- When an `inspect` result type is not a simple name (a pointer, reference,
  array, function or multi-word type), its fallback value is
  `std::type_identity_t<T>{}`; upstream emits `return char const*{};` for
  `-> *const char` (#724) (`inspect_pointer_result` port).
- A hexadecimal floating literal whose fraction follows `0x` directly, such as
  `0x.8p0`, is accepted; upstream reports the literal empty
  (`hexadecimal_fraction_without_digit` port).
- An octal literal is written `0o7`, which upstream passes to the Cpp1
  code, which reads the suffix `o7` (`octal_prefix` port). An integer literal
  that begins with a 0, as `010`, is an error; upstream passes it on, and
  Cpp1 reads it as 8 (`leading_zero_error` port).
- A floating literal whose `.` is followed by its exponent, `1.e5` or
  `0x1.p3`, or in a hexadecimal literal by a fraction beginning with a letter,
  `0x1.ap3`, is one literal, also before `(`; upstream reads one before `(`
  as a UFCS call, `1.e5()` as `e5(1)`, and ends one at the sign of its
  exponent, `1.e+5`, which the Cpp1 compiler rejects (`exponent_after_point`
  port).
- A character literal with an octal escape of more than one digit, such as
  `'\101'`, is accepted; upstream reports it unterminated
  (`octal_escape_character` port).
- A character literal whose universal character name names a code point that
  needs more than one code unit, such as `'\u00e9'` or `u'\U0001F600'`, is an
  error, as `'é'` is; upstream accepts it. A named character `'\N{...}'` in an
  unprefixed or `u8` literal is an error unless it names an ASCII character,
  as `'\N{LATIN SMALL LETTER A}'` does, and so is a universal character
  name above `10FFFF` or naming a surrogate in any literal, such as
  `U'\U00110000'` or `"\uD800"`; upstream reports every named character
  unterminated, an ASCII one too, and accepts the second, which GCC warns
  about or rejects in the Cpp1 code (`character_of_two_units_error` and
  `named_character` ports).
- A character or string literal whose numeric escape names a value that does
  not fit its code unit, such as `'\x100'`, `"\400"`, `u'\x10000'` or
  `U"\x100000000"`, is an
  error; upstream accepts it, and GCC truncates the value with a warning
  (`escape_out_of_range_error` port).
- `cpp2::to_string`, and so an interpolation, converts a floating-point
  value to the shortest text that reads back as the same value,
  `std::format("{}", x)`: `(0.1f)$` is `0.1`, `(1.0)$` is `1` and
  `(1e100)$` is `1e+100` (`interpolation_floating_point` port). Upstream's
  `std::to_string` prints six decimals, `0.100000`, `1.000000` and the 101
  digits of `1e100`, so the corpus programs that interpolate one print
  differently (`tests/corpus/`) (`interpolated_double` port).
- `cpp2::to_string`, and so an interpolation, converts a value that
  `std::format` formats as `std::format("{}", x)` before trying a member or
  free `to_string`, `std::to_string` or `operator<<`, as a format
  specification does, so `(p)$` and `(p:>8)$` of a class with a
  `std::formatter` and an `operator<<` both use the formatter, except for
  a range with a `to_string` or `operator<<` of its own, which both use, and
  `(nullptr)$` is `nullptr`; an enumeration with none of these conversions, as
  a Cpp1 `enum class` or `std::byte`, is its underlying integer, also with a
  format specification, so `(c:x)$` is hexadecimal
  (`interpolation_conversions` port). Upstream's prefers `operator<<`
  without a format specification, prints `false` for `nullptr`, and converts an `enum
  class` or `std::byte` as "(customize me ...)" (`interpolated_nullptr` and
  `interpolated_enumeration` ports).
- `cpp2::to_string` of a `std::pair` or `std::tuple` that `std::format`
  formats is `std::format("{}", x)`, as an element of a range is, with or
  without a format specification: `(p)$` is `(1, "a")`
  (`interpolation_conversions` port). Upstream's is `(1, a)` without a
  format specification and `(1, "a")` with one (`interpolated_pair` port).
- A string interpolation as a `static_assert` message, `static_assert(c,
  "(x)$")`, is `interpolation-lifetime`: the message is a `std::string` made
  at run time, never a constant; upstream emits it, which Cpp1 rejects when
  the condition is false (`interpolated_static_assert_message_error` port).
- A string interpolation held by a `==` constant, or initializing, assigned
  to or returned as a `std::string_view` or `std::span`, also by a
  statement parameter or an inspect's alternative, is
  `interpolation-lifetime`, and so is a view of it or a pointer into it
  (`"(x)$" as std::string_view`, `:std::string_view = "(x)$"`,
  `"(x)$".c_str()`) held by a view, a
  pointer or an object of deduced type, other than a statement parameter
  that binds a reference; upstream
  emits a constant that does not compile, or a view of a destroyed temporary
  (`interpolation_as_view_error` and `interpolated_constant_error` ports).
- Another temporary that a view, pointer or reference stored past its
  full-expression refers into is `dangling-view`, with the types and
  callees Clang resolves (not with `-translate-only`): a view made of it,
  as `x: std::string_view = mk()`, a result that a
  `[[clang::lifetimebound]]` parameter or a standard accessor refers into,
  as `first_word(mk())`, `mk().c_str()`, `opt().value()` or
  `vs().front()`, a member of it, also inserted into a standard container
  of views, `views.push_back(line.substr(0, 3))`, or stored in a view
  element of a list, `p: std::pair<std::string_view, int> = (mk(), 1)`,
  or a function expression or thread that captured any of these
  (the `dangling_view_*_error` ports). Upstream emits each, and the view
  dangles; Clang's own `-Wdangling` sees only some of them
  (`view_of_temporary_error` and `pointer_into_temporary_error` ports).
- A pointer or an array compared with a string literal, `p == "abc"` or
  `inspect p { is "abc" = ...; }`, is `pointer-string-comparison`, also for
  another string literal and for `p := "abc"`; upstream compares the
  addresses (`pointer_equals_literal_error` port).
- A character or string literal with an escape sequence Cpp1 does not have,
  such as `'\q'`, `"\e"` or `"\("`, is an error; upstream passes it to the
  Cpp1 code, where GCC warns and drops the backslash (`unknown_escape_error`
  port).
- In a string interpolation's expression, outside a character literal, a
  backslash before a character other than `"` and `\` is an error; upstream
  drops the backslash, so `(\n)$` reads the name `n` and `(\"a\nb\")$` is
  `"anb"` (`interpolation_backslash_error` port).
- In a string interpolation, a character literal is spelled as in Cpp1,
  without the string's escapes, so `('\\')$` works, and a string literal in
  it may hold an escaped quote before a `)`, so `(std::string(\"x\\\")\"))$` is
  `std::string("x\")")`, and interpolations and function expressions of
  its own, so `(\"(:(y) = y * 3;(2))$\")$` is `6`; upstream rejects these. The format specification follows the
  first top-level single `:` that does not begin an operand, as the `:` of a
  typed value or function expression after an operator does, where upstream
  takes the last single `:` anywhere, so `(:() = 42;():>4)$`,
  `(:(x) = x + 1;(2))$` and `(x == :int = 5)$` work; upstream rejects the
  latter two (`interpolation_character_literal` and `interpolation_typed_value`
  ports).
- An interpolated string literal is one call, so it is one operand of any
  operator, as in `"a(x)$".size()` and `(std::cout << ... << "(xs)$")`;
  upstream emits a bare `+` concatenation. Adjacent string literals are one
  operand whose pieces are evaluated left to right, also when a raw one
  interpolates, so `"m" $R"((x)$)" "n"` works; upstream rejects it. A `$R`
  literal without an interpolation is a Cpp1 raw literal, so `"m" $R"(n)"`
  works; upstream emits `"m"R"(n)"`, which does not compile. A comment in an
  interpolation, `(x /* note */)$`, is `interpolation-comment`; upstream drops
  a block comment and rejects a line comment (`interpolation_is_one_operand`,
  `raw_string_after_string` and `block_comment_in_interpolation_error` ports).
- A line comment ending with a backslash that is kept in the Cpp1 code, as in
  an expression split over lines, drops the backslash; upstream emits it, and
  the Cpp1 compiler splices the next line into the comment
  (`line_comment_backslash` port).
- A `}` may follow the end of a multi-line raw string literal on its line;
  upstream does not see it and reports a missing `}`
  (`brace_after_raw_string` port).
- An interpolation ends at the `)` that matches its `(`, so `(f()$)$`
  captures `f()`; upstream ends one at the first `)$` and rejects it. A
  format specification ends at the first `)`, and its quotes begin no
  literal, so `(x:\"^9)$` works, where upstream rejects it, and `(x:'^9)$`, as upstream;
  upstream reads `(x:)^9)$` with the fill `)`, which is an error here
  (`interpolation_nested_capture`, `format_fill_quote` and
  `format_fill_parenthesis_error` ports).
- In a raw interpolated string `$R"(...)"`, `(expr:spec)$` adds `"{:spec}"`
  as in ordinary strings; upstream rejects it as an ill-formed initializer
  (`raw_interpolation_format` port).
- A function expression's capture is named `_N` with a number that gives a
  name the function expression does not mention, nested function expressions
  and interpolations included, as a postcondition's is. Upstream names the
  first capture `_0`, so `_0` in the body reads the capture, not the
  namespace-scope `_0`, and a parameter `_0` does not compile
  (`capture_name_hides_global` port).
- A capture of an unexpanded parameter pack, `xs$...` or `(xs + 1)$...`, in a
  function expression or a postcondition, also in an interpolation
  `"((xs$ + ...))$"`, is a pack init-capture `..._0 = xs`; upstream emits
  `_0 = xs`, which does not compile (`pack_capture` port).
- A qualified UFCS call is a direct call: `x.N::f(args)` is `N::f(x, args)`,
  or the member call `x.N::f(args)` when `N::f` is a function with a
  `this` parameter of a type declared here or `N` is a base of the enclosing
  type or an element of its pack of bases, or a class (a type or type
  template parameter declared here, an alias, a name with template
  arguments, or a standard string, container, smart pointer, path or view, as
  `s.std::string::size()`; `ufcs_qualified_class` port), whose `f` is not declared here (when `N::f` has overloads both
  with and without `this`, or `N` names `x`'s declared type and no
  declaration here or standard class, as a Cpp1 class, it is
  `CPP2_UFCS(N::f)(x)(args)`, as upstream's, but
  `CPP2_UFCS(N<T>::template f<U>)` through a dependent qualifier, where
  upstream's `_QUALIFIED_TEMPLATE` macro omits `template` in the free call), and
  `123.u8()` is `static_cast<cpp2::u8>(123)`. Upstream emits `CPP2_UFCS(N::f)(x, args)`,
  whose member test GCC 15 rejects, so `vec.std::ranges::sort()` does not
  compile with GCC 15 (`qualified_ufcs_call` and `ufcs_fundamental_alias`
  ports).
- The object of a UFCS call `x.f(args)` is evaluated before the arguments,
  as in a member call: the call is curried, `CPP2_UFCS(f)(x)(args)`. The
  object of a checked subscript `x[i]` is evaluated before the index, as in
  Cpp1, through `cpp2::impl::in_bounds(x)[i]`. Upstream's
  `CPP2_UFCS(f)(x, args)` and `assert_in_bounds(x, i)` pass both as
  arguments of one call, whose order is unspecified; GCC evaluates the
  arguments first. Code that upstream generated does not compile against
  this runtime's `CPP2_UFCS` (`ufcs_object_before_arguments` and
  `subscript_object_before_index` ports).
- A call `y.f()` in the initializer of an object named `f` is a member call
  whatever the object's declared type (#863, #864). So is `x.f()` in a function expression when `f` finds an
  automatic local or parameter of an enclosing function, which upstream's
  free-call test names uncaptured. When `f` in `y.f<T>()` finds an object,
  the call is `y.template f<T>()`, where upstream's
  `CPP2_UFCS_TEMPLATE(f<T>)` does not compile (#889)
  (`member_template_call_named_as_local` and
  `function_expression_call_named_as_local` ports).
- In a member function, the fallback `f(x, args)` of a UFCS call `x.f(args)`
  never calls a member function that has `this`, which is written
  `this.f(x, args)`; it calls a function of a namespace, also one that such
  a member hides, or a member function without `this`. Upstream's
  `CPP2_UFCS(f)(x, args)` names what Cpp1 lookup finds, so in a type with a
  member `describe: (this, n: int)`, `n.describe()` is
  `this->describe(n)`, although it calls the free `describe: (n: int)`
  everywhere else (`ufcs_not_this_member` port); and Clang rejects it when
  that `f` has a deduced return type not yet deduced, as in
  `size: (this) -> _ = items.size();`.
  When those members hide a namespace's function `f`, also one of the
  namespace of `x`'s type that argument-dependent lookup would find, the
  fallback calls that function through a using-declaration in a lambda
  around the call;
  upstream's fallback finds the member, so the call does not compile
  (`ufcs_hidden_free_function` port) (`member_hides_free_function` port).
- A body-less virtual destructor, `operator=: (virtual move this);`, is pure
  and is defined, empty, after the type (`pure_virtual_destructor` port);
  upstream declares it pure without a definition, so a derived type does not
  link (`pure_virtual_destructor_definition` port).
- A type that is not final, with a virtual function and no written
  destructor, gets a public virtual destructor, defaulted, as `@polymorphic_base` and `@interface`
  generate (`virtual_destructor` port), and a `@union`'s generated destructor
  is virtual then (`union_virtual_destructor` port); upstream's destructor is not
  virtual, so deleting a derived object through a base pointer skips the
  derived destructor, and its generated ones are `{ }`, which a constant
  evaluation cannot call (`implicit_virtual_destructor` port).
- A typed `in` statement parameter whose initializer is a list `()` or `(a, b)`
  or a construction `T(args)` is a `T const` object, so
  `(_: std::unique_lock = std::unique_lock(m))` deduces its
  template arguments (#1003), and a typed `move` or `forward` one a
  `T` object, as a `copy` one is; it binds
  one value `(x)` as `= x` does (`statement_parameter_constructs` port)
  (`statement_parameter_deduces_template` port).
- `uint` is a Cpp2 fundamental type alias like `ushort` and `ulong`. Upstream
  emits it unchanged, which compiles only where the C library declares a
  global `uint`.
- A fundamental type after the global `::`, `::int` or `::i32`, is
  `global-fundamental-type`, since no namespace holds it; upstream emits
  `::int`, which does not compile (`global_fundamental_type_error` port).
- A function type after `is` or `as`, `p is *(x: int) -> int` or
  `f is (x: int) -> int`, is a type-id; upstream reports that `is` must be
  followed by a type-id or an expression (`is_as_function_type` port).
- `x is C` with a concept `C` declared in the same file is
  `C<CPP2_TYPEOF(x)>` (with any written arguments after it), also in an
  `inspect` alternative; upstream emits `cpp2::impl::is<C>(x)`, which does not
  compile for a concept (`is_own_concept` port).
- A subject of `is` or `inspect` that is visibly a type, `T is X` for a
  template type parameter, fundamental type, type declared here or type-id
  marked `type`, is a
  compile-time query on the type, and a value after it, `T is 0`, is
  `type-subject-value`, as is such a type before `as`, `T as U`, and one in
  parentheses after `is`, `x is (T)`, is `type-as-operand`; upstream
  emits `cpp2::impl::is<X>(T)`, `cpp2::impl::is(T, 0)`,
  `cpp2::impl::as_<U>(T)` and `cpp2::impl::is(x, (T))`, which do not compile
  (`type_is_type`, `type_is_value_error` and
  `is_parenthesized_fundamental_type_error` ports).
- After `is`, `true`, `false`, `nullptr` and an operand beginning with `!`
  are values, so `b is true`, `p is nullptr` and `is !0 = v;` work; upstream
  reads the keywords as type-ids and rejects `!` in an inspect alternative
  (`is_keyword_value` and `inspect_not_alternative` ports).
- The postfix `--` generated from a prefix `operator--` applies `--`; upstream's
  generated free postfix `--` applies `++`. A non-member `++` or `--` on a
  type declared here that cannot be copied gets no postfix form, as a member
  one does not, and one on a type of Cpp1 code gets one that requires a
  copyable operand; upstream generates one that copies it, which does not
  compile for either. A postfix form whose prefix form returns `void` applies
  it; upstream's returns the copy from a `void` function
  (`postfix_decrement_of_free_operator` port).
- A checked comparison passes the literal `0` as `cpp2::impl::zero`, so a
  comparison category compares with it: `(a <=> b) < 0` and `a <=> b < 0`
  work. Upstream passes an `int`, which `std::strong_ordering` does not
  compare with, so neither compiles there (`compare_ordering_with_zero` port).
- A chained comparison passes its operands by reference, in order, to nested
  lambdas, `[](auto&& _0){ return [&](auto&& _1){ return [&](auto&& _2){ ...
  }; }; }(a)(b)(c)`, so it copies none and compares objects that cannot be
  copied. Upstream captures copies, `[_0 = a, _1 = b, _2 = c]{ ... }()`
  (`chained_comparison_uncopyable` port).
- A chained comparison in a `requires` clause or a type repeats its middle
  operands, `(cmp_less(a,b) && cmp_less_eq(b,c))`. Upstream holds them in a
  lambda there too, which differs in each declaration of a template, so a
  call to a template with such a signature is ambiguous
  (`chained_comparison_in_requires` port).
- A data member declared before a base is constructed as any member is, so
  it may be set from a list, `w = (x, 2);`, or by the explicit
  constructor of a type written in Cpp2, `c = (x);`, in a constructor or its default initializer. Upstream
  initializes its helper base as an aggregate from the value, which is too
  many initializers or no conversion (`member_before_base_from_list` port).
- A type template may declare a data member before a base: its helper base
  is a template of the type's parameters. Upstream declares the helper
  outside the template, where the member's type cannot name them
  (`member_before_base_in_template` port).
- A `@union` alternative, a typed temporary `:T = (x)` and a `-> forward`
  return may have any Cpp2 type, such as `*const char` or a function
  pointer. Upstream's `@union` cannot parse its `sizeof(*const char)`, its
  `char const*{x}` does not compile, and it rejects `-> forward` before a
  function type (`union_of_pointer_type`, `typed_temporary_of_pointer_type` and
  `forward_return_of_function_pointer` ports).
- A call through a function pointer, `fp(3)`, is what the function returns,
  so `fp(3)++` and `make()[0]` are not pointer arithmetic, and a local
  deduced from a comparison of pointers, `same := p == q;`, is a `bool`.
  Upstream treats both as pointers and rejects arithmetic on them
  (`function_pointer_result_arithmetic` and `pointer_comparison_result` ports).
- `*` or `&` after an operand and before `!` or the `:` of a typed value or
  function expression is binary, so `a * !b`, `a * :int = 4` and
  `a * :() = 5;()` multiply; upstream reads a postfix `*` there and rejects
  what follows (`multiply_by_not` and `multiply_by_typed_value` ports).
- `not` at the end of a line, before a comment or before `(` is the operator
  `!`, as `not` followed by any other whitespace is. Upstream lexes it as a
  name there, so `not(b)` calls a function `not` (`not_at_line_end` port).
- `inspect: ...` at the start of a declaration declares `inspect`; upstream
  reports an `inspect` statement there in a function or type body
  (`function_named_inspect` port).
- An escaped passing style is a name, as `(__identifier__in: int)`, a
  statement parameter `(__identifier__in := 1)`, a parameter type
  `(x: __identifier__in)` or a return type `-> __identifier__forward`;
  upstream rejects it (`escaped_passing_style_name` port).
- `unsafe { ... }` at the start of a statement in a function body is a
  block in which the run-time checks of subscripts, null dereferences,
  division and comparisons, and with `-checked-arithmetic` of arithmetic,
  are off and pointer arithmetic is permitted (LANGUAGE.md, "Unsafe
  blocks"); it lowers to a block marked `// unsafe`. Upstream has no such
  block and turns checks off only file-wide, with its `-no-*-checks` flags,
  or per expression, as `unchecked_subscript(a, i)`. `unsafe` elsewhere is
  a name, as upstream (`unsafe_block` port).

## Rejected where upstream accepts

These programs are rejected during translation. In most cases upstream emits
Cpp1 that the Cpp1 compiler rejects, and the item says so. The typed checks
among them (`mixed-sign-comparison`, `narrowing-assignment`,
`division-by-zero`, `shift-count`, `pure-virtual-call`, `nullopt-test`,
`pointer-string-comparison`, the lifetime checks `invalidated-view` and
its family, `escaping-borrow`, `escaping-store` and
`owned-borrow`, `delete-through-base`, `unknown-holder-last-use` and the
pointer checks other than arithmetic on an address `x&`) run with the
in-process Clang check; with `-translate-only` they do not run, and what
the Cpp1 compiler reports remains.

- `o is std::nullopt_t` of a known `std::optional`, which is never true,
  is `nullopt-test`; upstream emits the constant false test. `o is void`
  tests for no value (`is_nullopt_t_error` port).
- A call of an undeclared function named as a passing marker, `move (x).m`,
  `f(out (y))`, is `argument-passing` ("a passing marker is followed by a
  name: write 'move x.m'"); upstream emits the call, which Cpp1 reports
  undeclared or resolves to `std::move` by argument-dependent lookup
  (`passing_marker_call_error` and `move_marker_call_error` ports).

- A Cpp2 section nested more than 256 levels deep is `nesting-too-deep`,
  counting each bracket and template argument list as a level and each
  chained operator or `::` as a quarter level, so an `else if` chain of more
  than about 1000 links, a chain of more than about 500 UFCS calls or a name
  of more than about 1000 qualifiers is rejected
  ([LANGUAGE.md](LANGUAGE.md#limits)). Upstream translates such chains, and
  overflows its stack on brackets nested a few thousand levels deep.
- A non-member `operator,: (a: X, b: X) -> bool = true;` is a Cpp2
  declaration, and overloading `,` is `operator-overload`, as overloading
  `&&`, `||` or unary `&` is for both translators. Upstream reads the line
  as Cpp1 and passes it through, and rejects a member `operator,` as an
  invalid statement (`comma_operator_declaration_error` port).
- A template template parameter, `C: <T> type`, is
  `template-template-parameter` ("template template parameters are not
  supported"). Upstream drops the `<T>` and declares `typename C`, so a use
  such as `C<int>` does not compile (`template_template_argument_error` port).
- A namespace, type or type template parameter named `cpp2` or `std`, other
  than a namespace with a body at file scope, is `reserved-namespace-name`; upstream
  emits it, and the `cpp2::` and `std::` names of the code it hides do not
  compile (`namespace_named_std_error` and `type_named_cpp2_error` ports).
- A namespace declared in a function body is `local-namespace`, as a local
  function and a local type are for both translators. Upstream emits the
  namespace inside the function, which does not compile (`local_namespace_error`
  port).
- A `requires` constraint ends at its first `==`, so one whose `==` a
  top-level `=` follows, `requires T::value == 3 = 6`, would leave the body
  `3 = 6`, and is `requires-comparison`. Upstream emits the assignment, which
  does not compile (`requires_comparison_then_body_error` port).
- A `requires` clause may have a message, `requires C else "message"`, which
  ends the error of a call that fails `C`. Upstream does not parse it
  (`requires_message` port).
- One object passed as `out` twice in one expression, `f(out x, out x)`, is
  `out-argument-twice` (alternatives of one `inspect` may each pass it).
  Upstream accepts it; for a deferred local the second initialization fails
  at run time (`out_argument_repeated_error` port).
- An `out` parameter with a default argument, `out x: int = 3` or
  `out x := 3`, is `out-parameter-default`, since the argument is the
  caller's object. Upstream emits a default that does not convert to
  `cpp2::impl::out<T>` (`out_parameter_with_default_error` port).
- A local without an initializer whose type is visibly a reference,
  `r: cpp1_ref<int>;` or an alias of one, is `uninitialized-reference`: a
  reference is bound where it is declared. Upstream emits
  `deferred_init<int&>`, which does not compile. So is an `out` parameter of
  such a type, `out r: cpp1_ref<int>`, for which upstream emits
  `cpp2::impl::out<int&>`, which does not compile
  (`uninitialized_reference_error` and `out_parameter_of_reference_type_error`
  ports).
- A `static` local without an initializer, `static x: int;`, is
  `uninitialized-static`. Upstream emits a `static deferred_init<int>` that
  its first assignment constructs on every call, which fails the
  construction's contract check on the second call (`uninitialized_static_error`
  port).
- A `{` or `}` in a string interpolation's format specification, as in
  `"(x:{})$"`, is an error; upstream emits a format string that `std::format`
  rejects at run time (`interpolation_format_brace_error` port).
- An interpolated string literal holds every character of its text, so
  `"a\0b(x)$"` holds a null character and the `b`; upstream's ends the
  first piece at its null character (`interpolated_null_character` port).
- A string literal's interpolations are evaluated left to right, joined by
  one braced list, `cpp2::impl::concat({...})`; upstream joins them with
  `+`, whose operands are unsequenced, so `"(next())$ (next())$"` prints
  `2 1` under g++ (`interpolation_order` port).
- An empty string interpolation, `"()$"` or `"( )$"`, is
  `empty-interpolation`; upstream emits `cpp2::to_string()`, which does not
  compile (`interpolation_without_expression_error` port).
- An interpolation in a prefixed string literal, `u8"(x)$"` or
  `$u8R"((x)$)"`, is an error; upstream emits `u8"" + cpp2::to_string(x)`,
  which does not compile, and rejects the raw form as an ill-formed
  initializer (`interpolation_in_prefixed_literal_error` port).
- An interpolation in a string literal with a suffix, `"a(x)$b"sv`, is an
  error; upstream applies the suffix to the last piece,
  `"a" + cpp2::to_string(x) + "b"sv` (`interpolation_in_suffixed_literal_error`
  port).
- A prefixed or suffixed string literal adjacent to an interpolated one, as
  in `"(x)$" L"b"` or `"(x)$" "b"s`, is an error; upstream joins them, which
  does not compile (`prefixed_literal_beside_interpolated_error` port).
- A destructor with template parameters, `operator=: <T> (move this)`, is
  `destructor-template`. Upstream emits a member template destructor, which
  does not compile (`destructor_template_error` port).
- An `operator=` in a type without a `this` parameter, `operator=: (x: int)`,
  is `operator-assignment-this` (`assignment_without_this_error` port).
  Upstream emits a static `operator=`, which does not compile, and rejects
  only one without any parameter (`assignment_without_this_parameter_error`
  port).
- An `operator=` with the Cpp1 body `= default;` is
  `operator-assignment-default`, since `= { }` is memberwise. Upstream emits
  the name `cpp2_default`, which is not declared
  (`assignment_default_body_error` port).
- An `operator==` or `operator<=>` with the body `= default;` is
  `comparison-default`, since one without a body is memberwise. Upstream
  returns `cpp2_default`, which is not declared (`comparison_default_body_error`
  port).
- In a `@cpp1_rule_of_zero` type without a constructor, a base initializer
  other than `()`, `this: B = (7);`, is `rule-of-zero-base-initializer`,
  since Cpp1's default constructor never runs it. Upstream drops it. So is
  the initializer of a data member declared before a base that names
  another member of the type, `b: int = a + 1;`, since the member's helper
  base holds it, where the type's members are not in scope
  (`rule_of_zero_base_value_error` port).
- A parameter of an `operator=` named as a name that a default initializer
  it evaluates uses, `y: int = k;` with `operator=: (out this, k: int)`, is
  `parameter-hides-default`. Upstream's generated assignment then assigns the
  parameter (`parameter_named_as_default_value_error` port).
- The assignment generated from a constructor sets a member that a parameter
  of the same name hides, by its default initializer or a leading `x = x;`,
  as `this->x`, as the constructor's member initializer sets it. Upstream's
  assigns the parameter, which does not compile or leaves the member as it is
  (`assignment_parameter_hides_member` port).
- A constructor statement after those that begin its body that changes a
  `copy` or `move` parameter with the name of a data member, `x = 0;`, is
  `parameter-hides-member`, since `x = v;` at the beginning sets the member.
  Upstream changes the parameter (`parameter_hides_member_error` port).
- `this = that;`, or `this = x;` for the parameter `x`, in a constructor
  from which an assignment is generated is `recursive-assignment`, since that
  assignment would call itself; upstream emits it, which recurses until the
  stack overflows (`whole_object_assignment_error` port).
- In a constructor or assignment, a `Base = value;` or `member = _;`
  statement after the leading statements that set the bases and data members
  in declaration order (types.md "memberwise operator="), or in a nested
  block, is
  `base-initialization-order`. Upstream emits it as a statement, which does
  not compile (`late_base_initialization_error` and
  `member_default_after_statement_error` ports).
- A mention of a member in a written assignment, `operator=: (inout this,
  that)`, after the member was set implicitly, from `that` or its default,
  because the body does not begin with `m = v;`, is `member-already-set`;
  upstream runs the statement, which finds the new value where the code
  reads as if it found the old one (`member_already_set_error` port).
- In a constructor's preconditions, their groups and flags included, and
  leading `member = value;` and
  `Base = value;` statements, and in a default member or base initializer, a
  read of a data member not yet initialized there, as in `x = y; y = 2;`,
  `this.y`, `(this).y` or `x: int = y;` before `y`, or of a data member of a base not
  yet initialized, as in `x: int = b_member;` before `this: B`, is
  `use-before-initialization`, as for a local, and so, in a leading
  statement or default initializer, are `this` whole (`g(this)`) and a
  call of a member function with `this`; taking an address, `this.b&` or
  `(this).b&`, is not a read. Bases and members, those
  with a default initializer included, are initialized in declaration
  order, after the preconditions. Upstream emits the read of the
  uninitialized member (`member_initialized_from_later_member_error` port).
- A `@copyable` type, `@value` and `@basic_value` included, that declares
  `(out this, that)` and `(out this, move that)` or `(inout this, move that)`
  but not `(inout this, that)` is `value-partially-copyable`, since the move
  function keeps the copy assignment from being generated and metafunctions.md
  says a copyable type has one. Upstream accepts it
  (`value_without_copy_assignment_error` port).
- `@basic_value` and `@value` generate no default constructor beside a
  constructor callable without arguments, one whose parameters all have
  defaults or are a pack (`value_default_arguments` port). Upstream
  generates one beside it, which is ambiguous with a constructor whose
  parameters have defaults (`value_constructor_with_defaults` port).
- An assignment does not reset a data member a metafunction generated from
  its default initializer, so a `@union`'s converting assignment, such as
  one generated from `operator=: (out this, x: int) = { set_n(x); }`, keeps
  the storage for `set_n` to destroy the alternative it replaces
  (`union_converting_assignment` port). Upstream resets the storage and
  discriminator first, which leaks the alternative
  (`union_converting_assignment_leak` port).
- A `@union`'s `set_x(args...)` assigns an active alternative
  `T(args...)`, initialized with parentheses as `std::construct_at` initializes
  an inactive one (`union_set_arguments` port). Upstream assigns `T{args...}`,
  so `set_name(3u, 'x')` is `"xxx"` only when the union holds no name, and a
  narrowing error otherwise (`union_set_active_alternative` port).
- A `@union`'s `set_x` that replaces another alternative makes the new value
  first, into a local that it then moves into the storage, so arguments that
  refer into the old alternative stay valid (`union_set_arguments` port);
  with no alternative held it constructs in place. Upstream destroys the old
  alternative first. The accessors, the assignment of an active alternative
  and the destruction use `std::launder` on the storage's address, which
  upstream reinterprets alone (`union_set_from_other_alternative` port).
- A `@union`'s copy or move assignment from a union that holds no
  alternative leaves the target empty, destroying the alternative it held
  (`union_empty_assignment` port). Upstream's sets only an alternative the
  source holds, so the target keeps its own (`union_assign_empty` port).
- A converting constructor generates no assignment from its parameter's
  type when an assignment from that type is written, also when one of them
  names the type through an alias of this translation unit, `x: I` beside
  `x: int` for `I: type == int;`, names a function type's parameters
  otherwise (`converting_assignment_alias` port), or names template
  parameters of another name in the same position, `<T> (out this, x: T)`
  beside `<U> (inout this, y: U)` (`template_conversion_assignment` port).
  Upstream compares the names, so it generates a second assignment from the
  type, which Cpp1 rejects as a redefinition
  (`converting_assignment_through_alias` port).
- An `operator=` parameter after `this` of the type's own type, `x: X` in
  `X` or `x: X<T>` in the template `X<T>`, is `operator-assignment-that`
  (it must be `that`). Upstream has a check for `x: X` that never fires: it
  accepts the parameter in every passing style and emits it beside the
  deleted copy constructor and copy assignment it declares, which an `in`
  parameter conflicts with (`own_type_parameter_error` port).
- In a constructor, `member = _;` or `Base = _;` for a member or base
  without a default initializer is `member-not-initialized`: only an
  assignment may skip setting one. Upstream leaves it uninitialized. One
  with a default initializer takes it, after the preconditions, and a
  skipped base its declared initializer `this: B = (v);`, also in a copy or
  move constructor and in the assignment generated from the constructor,
  which so sets every member (`skipped_base_default` port). Upstream
  default-constructs the base, checks the preconditions after a skipped
  member's default, and leaves a skipped member or base as it is in the
  generated assignment.
- A generated assignment, from a copy constructor, from a
  written assignment or by a metafunction such as `@value`, that would
  assign a `const` data member or one whose type is `cpp1_ref<T>` or
  `cpp1_rvalue_ref<T>`, or a Cpp2 alias of one, or a copy assignment that
  would copy from `that` a member of a Cpp2 type without a copy assignment,
  as a `@copy_constructible` type (`member_without_copy_assignment_error`
  port), is `generated-assignment-member`, reported at the
  member, also in a type template whose assignment is never used
  (`generated_assignment_member_error` port), as is a written assignment
  that sets such a member by default, from `that` or its default initializer. The message says how to do
  without the assignment: write the move constructor beside
  `(out this, that)`, use `@copy_constructible`, or leave the member with
  `m = _;` in the written assignment. Upstream emits the assignment, which the Cpp1 compiler
  rejects inside the generated function
  (`copy_constructor_with_const_member_error` port).
- A converting constructor gives no assignment in a type with a `const` or
  reference data member, or one whose type has no copy assignment (a
  standard mutex, condition variable, `std::thread`, `std::jthread`,
  `std::atomic_flag`, `std::once_flag`, semaphore, `std::seed_seq` or
  `std::random_device`, a `std::array` of one
  or of `std::atomic<T>`, or a Cpp2 type without one), which the assignment could
  not set
  (`converting_unassignable_member` port); a written converting assignment
  may leave it with `m = _;`. Upstream generates the assignment, which the
  Cpp1 compiler rejects (`converting_constructor_const_member` port).
- A `@union`'s converting constructor gives an assignment that assigns a
  constructed value, `*this = U(x)`, which replaces the active alternative
  also on a path where the constructor sets none; upstream's empties the
  assigned object without destroying the old alternative, and runs the
  constructor's body on it.
- A move function generated from a `throws` copy function is not
  `noexcept`; upstream's is, so an exception the copy code throws
  terminates (`generated_move_from_throwing_copy` port).
- Constructing the type from `that` whole in its own copy constructor
  (`operator=: (out this, that)`), as `x := that`, `that$` in a function
  expression or a postcondition, `T(that)` or an argument `that` or
  `move that` of a `copy` parameter of the type or of a type the call
  deduces, `_` or `U` of `f: <U> (copy x: U)`, also the object of a UFCS
  call `that.f()` that no member takes, or in its move constructor
  (`operator=: (out this, move that)`) where `that` is moved, is
  `recursive-construction`: it calls the constructor again. Upstream emits
  it, which recurses until the stack overflows, and crashes while
  translating a capture `that$`. Its members can be used, `that.n` and
  `that.n$`. Copying the object whole in a copy constructor, `this$` or
  `x := this`, is the same error; upstream emits `_1 = (*this)`
  (`copy_in_copy_constructor_error` port).
- In an expression, a joined `>=` or `>>=` is an operator and never closes a
  template argument list, so `std::is_same_v<int, int>>=0` is rejected; write
  `std::is_same_v<int, int> >= 0`. Upstream splits it when the `<` touches the
  preceding name, but whitespace is not significant in Cpp2 (functions.md),
  and without that rule `f(a < b, c >= d)` would read `a<b, c>` as a template
  argument list. After a type, as in `v: std::vector<int>= ();`, the `=` is
  never a comparison, so there `>=` closes the list as upstream. Likewise a
  joined `>>` followed by an operand is a shift, so `x<y>>1` is
  `x < (y >> 1)`; upstream reads `x<y> > 1` there, and a shift only when
  the `<` is spaced from `x` (`greater_equal_after_template_name_error` and
  `shift_after_less` ports).
- A template parameter declared twice, and a pack before the last parameter of
  a template that is not a function, are diagnosed; upstream emits both
  (`duplicate_template_parameter_error` and `template_pack_not_last_error`
  ports).
- A template declared in a function body, `a: <T> type == std::vector<T>;`,
  `k: <T> int == 1;` or `v: <T> int = 0;`, is `local-template`; upstream emits
  a block-scope template, which Cpp1 rejects. A data member with template
  parameters is `data-member-template`, and an object with a
  `requires` clause but no template parameters is `requires-without-template`, as
  a type is; upstream emits the member and the object, and Cpp1 rejects them
  (`local_template_error`, `data_member_template_error` and
  `requires_on_object_error` ports).
- A virtual function that deduces its return type (`f: (virtual this) = 1;`,
  `-> _`) is rejected, since Cpp1 does not allow it; upstream emits
  `virtual auto`, which GCC accepts and Clang rejects
  (`virtual_function_deduced_result_error` port).
- A virtual function (`virtual`, `override` or `final this`, or an
  `@interface` function) with named returns is `virtual-named-returns`: each
  class would declare its own result type, which Cpp1 rejects as an invalid
  covariant return type. Upstream emits that Cpp1 (`virtual_named_return_error`
  port).
- A virtual function with template parameters, a `forward` parameter, a
  parameter pack whose type expands no enclosing class's pack or a deduced
  parameter type is `virtual-template`; upstream emits a virtual
  template, which Cpp1 rejects, or for an `@interface` function a pure
  specifier before the `requires` clause, which does not parse
  (`virtual_function_template_error` port).
- A virtual function beside a function that is not virtual with the same
  name and Cpp1 parameter types other than `this` (`f: (virtual this)` and
  `f: (inout this)`) is `virtual-this-overload`; upstream emits the
  virtual one without a ref-qualifier and the other with one, which Cpp1
  rejects ("cannot be overloaded") (`virtual_and_plain_this_overload_error`
  port).
- A `forward` named return value, `-> (forward r: int)`, is
  `forward-named-return`, though functions.md lists `forward` as a return
  kind: the named value is a local the body initializes, so it cannot be a
  reference. Upstream emits Cpp1 that does not compile
  (`forward_named_return_error` port).
- A named return value declared as a pack, `-> (xs...: int)`, is
  `invalid-named-return`. Upstream drops the `...` and returns one `int`
  (`named_return_pack_error` port).
- An object, function, type, alias or namespace declared as a pack,
  `xs...: int = 1;`, is `pack-declaration`. Upstream reads one at namespace
  scope as Cpp1, and drops the `...` of a member or local
  (`pack_declaration_error` port) (`local_object_pack_error` port).
- A named return value with the name of a parameter, `f: (r: int) -> (r: int)`,
  is `duplicate-named-return`, as one with the name of an earlier named return
  value is. Upstream emits a local that shadows the parameter, which does not
  compile (`named_return_names_parameter_error` port).
- A `return;` where a local or parameter hides a named return value,
  `(copy r := 5) { return; }`, is `hidden-named-return`. Upstream returns
  the hiding object, or emits Cpp1 that does not compile
  (`hidden_named_return_error` port) (`return_of_hidden_named_value_error`
  port).
- Overloads with named return values in one namespace or type have distinct
  result types, `f_ret` and then `f_ret_2`, `f_ret_3`, ...
  (`named_return_overloads` port). Upstream declares `f_ret` for each, which
  does not compile unless their result types are the same. A result type skips a name that its scope declares, so
  `f` beside a function `f_ret` returns `f_ret_2` (`named_return_name_taken`
  port); upstream declares `f_ret` beside it. A namespace shares these names
  with its anonymous namespaces, whose names its lookup finds
  (`named_return_anonymous_namespace` port); upstream emits an `f_ret` in
  each, which lookup finds as ambiguous (`named_return_overload_types` port).
- A namespace function's result struct, or the alias of its single named
  return value, is in an inline namespace named
  after its file and a hash of its path as given and its text
  (`inline namespace cpp2_returns_main_cpp2_1b2c3d4e { struct f_ret
  {...}; }`), so the structs of functions of one name in two translation
  units, also of two files of one name in two directories, are distinct types (`named_return_link` port). Upstream declares
  `struct f_ret` in each, two definitions of one class, whose inline
  destructors the linker merges. The function names its result type by
  its full path, `-> ::N::cpp2_returns_main_cpp2_1b2c3d4e::f_ret` for a
  function of namespace `N` (unqualified in an anonymous namespace, which
  cannot be named), and an overload of a function of an included `.h2`
  header takes the next name, `f_ret_2` (`named_return_header_overload`
  port); upstream declares `struct f_ret` twice.
- A member function's result struct that names a type incomplete where the
  function is declared, its own type or an enclosing one, also in a template
  argument (`split: (this) -> (left: Range, right: std::optional<Range>)`),
  is declared in the class
  and defined after the outermost type, and one that holds a later nested
  type follows that type (`named_return_own_type` port). Upstream defines
  the struct in the class, which does not compile (`named_return_of_own_type`
  port).
- A capture in a function expression's signature outside its contracts and
  its named return value's initializer, in its parameters `:(a: int = k$)`, its return type or its `requires` clause,
  is `capture-in-signature`, since the lambda's signature cannot read its
  captures. Upstream emits a signature that names the capture, which does
  not compile. One in the body in a template argument or the value of a
  `==` local, `std::array<int, x$>`, is `capture-in-constant-expression`,
  since a capture is not a constant; upstream emits it, which does not
  compile (`capture_in_signature_error` and `capture_in_constant_error` ports).
- A capture's expression is one value, checked as any other expression, in
  a function expression and in a postcondition: `(x + )$`, `(a, b)$` and
  `(x = 2)$` are errors, and so are `x.get$()` for a member function `get`
  of a type declared here and `T$` for a type, namespace or concept `T`
  declared here. Upstream emits most of them, which then do not
  compile, or runs the assignment where the capture is taken
  (`capture_of_assignment_error` port).
- A capture that names a parameter or local of its own function expression,
  `:(y: int) = y$ + 1`, is `capture-own-name`, since the capture is evaluated
  where the function expression is written, outside it. In a function
  expression nested in another, a capture of a parameter or local of a
  function outside the outer one is `invalid-capture`, since it is not in
  scope there. Upstream emits both captures, which do not compile
  (`capture_of_own_parameter_error` port).
- A name in a function expression that finds a parameter or local of a
  function outside it without a capture, `:() = y + 1`, or the function `f`
  that such a local holds in `x$.f()` on an object without a member `f`, is
  `uncaptured-name`. Upstream emits it, which does not compile, or in a
  member function captures it by reference (`[&]`) (`name_without_capture_error`
  and `uncaptured_name_in_member_error` ports).
- Contracts on a function without a body (a pure virtual or `@interface`
  function, a defaulted `operator==`) are `contract-without-body`, since
  they are checked in the body; upstream drops them silently
  (`contract_on_pure_virtual_error` port).
- A constraint `_ is C<...>` whose `C` names a declaration in the same file
  that is not a concept, or that is not a name (`_ is int`, `_ is *T`,
  `_ is decltype(e)`, `T: type | C`), is `constraint-not-concept`, also
  with `-translate-only`. Upstream leaves it to the Cpp1 compiler.
  A concept's arguments and constraint satisfaction are left to the Cpp1
  compiler in both (`constraint_not_a_concept_error` port).
- A `main` that returns `void` (no return type, or `-> void`) is emitted as
  `int` and takes no `return` (`void-main-return`); upstream emits `return;`
  there, which Cpp1 rejects (`return_in_void_main_error` port).
- A function type's parameter that is `*(int)`, `*(x)`, `this`, has a default
  or is a pack of a type that holds none is diagnosed, as is a function type
  without `-> R`, `*(x: int)`; upstream drops a default, and emits invalid
  Cpp1 for the others (`function_type_parameter_error`,
  `function_type_unnamed_parameter_error`,
  `function_type_pack_without_pack_error` and
  `function_type_without_result_error` ports).
- A pack of function pointers, `fs...: *(x: int) -> int`, deduces its
  elements as any typed pack does; upstream drops the pack's name
  (`function_pointer_pack` port).
- Every prefix `*` is rejected, including `2 * *p`, since common.md lists only
  `!`, `+` and `-` as prefix operators; `reinterpret_cast` is rejected with the
  other Cpp1 casts, and `unchecked_cast` covers it. Upstream rejects a prefix
  `*` that begins an expression, emits `2 * *p` as Cpp1 that does not compile,
  and accepts `reinterpret_cast` (`reinterpret_cast_error` port).
- A call of a fundamental type with one argument, `int(d)`, `123.u8()`, of
  a standard integer alias, `std::uintptr_t(p)`, or of a type alias declared
  here for any of these or a pointer type, also by a Cpp1 line, `using P =
  int*;`, of an enumeration a Cpp1 line declares, or of a type template
  parameter, and also as UFCS, `p.P()`, is
  `static_cast<T>(x)`, so `i64(p)` for a pointer and `P(cp)` for a
  `*const int` that `P` makes a `*int` do not compile
  (`fundamental_conversions` port); upstream emits Cpp1's functional cast,
  which reinterprets the pointer and casts away const
  (`pointer_to_integer_call_error` and `const_removing_alias_call_error` ports).
- An assignment is never a value: `x: int = a = 3`, `g(a = 3)`, `return a = 3`,
  the body `f: () -> int = a = 3`, `(c += b) += b`, a fold operand `(x = f(), ...)`
  and an assignment fold used as a value, `y := (r += ... += xs)`, are `chained-assignment`,
  and `if a = 3` is `assignment-condition`. Upstream rejects only a chain
  `c = b = a`, also the statement `(r += ... += xs);`, which is allowed here,
  and, as a parse error, `if a = 3` (`assignment_argument_error`,
  `assignment_fold_statement` and `assignment_condition_error` ports).
- `n++` and `n--` are not values: `a := n++`, `v[n++]`, `f(n++)` and
  `return n++` are `increment-value`, and `n++; a := n;` is written instead.
  Upstream accepts them and emits `++n`, so `a := n++` is the new value, where
  Cpp1's is the old one, and `i++ + i++` is the undefined `++i + ++i`
  (`increment_value_error` port).
- One value, `x: T = v` or `x: T = (v)`, calls no `explicit` constructor of a
  Cpp1 type, and is no list of one element: it is accepted where Cpp1 accepts
  `T x = v;`, and else `explicit-initializer`, as `s: std::string = view`,
  `v: std::vector<int> = 5` and `l: std::lock_guard<std::mutex> = (m)`. The
  type is named to call one, `v := std::vector<int>(5)`. Upstream emits
  `T x {v};`, which calls any constructor, so `v: std::vector<int> = 5` is one
  element and `v: std::vector<std::string> = 5` is five
  (`explicit_initializer_error` port). `(5,)` is a list of one element
  in both, and `v = (5)` is one upstream only.
- A comparison operator must return `bool`, and `operator<=>` one of the three
  `std::` ordering categories or a deduced type (`comparison-return-type`),
  read through the type aliases and namespace aliases declared here; a name
  that Cpp2 code does not declare, other than one in `std`, is left to the
  Cpp1 compiler (`comparison_return_alias` port). Upstream checks by
  substring, so it accepts any type whose spelling contains
  `strong_ordering` and rejects an alias of one (`comparison_result_alias` and
  `comparison_result_spelling_error` ports).
- The runtime support names (`unchecked_*`, `finally`, `cpp1_ref`,
  `cpp1_rvalue_ref`) are reserved: declaring one is `reserved-support-name`.
  Upstream qualifies the declaration, `auto cpp2::unchecked_div(...)`, which
  does not compile (`support_name_declaration_error` port).
- An `in` parameter of type `cpp1_rvalue_ref<T>` is a `T&&`
  (`cpp1_reference_parameters` port); upstream's `cpp2::impl::in<T&&>` is
  `T&`, which binds no rvalue and overrides no Cpp1 function taking `T&&`
  (`cpp1_rvalue_ref_parameter` port).
- A `<`, `<=`, `>` or `>=` whose operands are integers of different
  signedness, by the types Clang gives them in each instantiation, is
  reported as `mixed-sign-comparison` at each comparison by the in-process
  Clang check. Upstream also rejects it, but only through the
  `static_assert` in `cpp2::impl::cmp_*` when the Cpp1 is compiled, once per
  pair of types, which is all that remains with `-translate-only`. An unsigned type narrower than
  `int`, as `u8`, promotes to `int` and is not mixed-sign in either check, so
  `u < i` for a `u8 u` and an `int i` compiles; upstream's `static_assert`
  rejects it. So are `==`, `!=` and an
  `is` test or inspect pattern with a value, as `u == -1` and `u is (-1)`
  for an unsigned `u`, and `i == 0xFFFF'FFFF` for a signed `i`, which
  upstream compiles as Cpp1's `==`. A literal of a signed type that is not
  negated compares with either signedness, so `u > 0` is accepted, where
  upstream requires `0u`, and so does a name of an object declared `==` to
  one, as `u < N` for `N: i32 == 10;`
  (`mixed_sign_less_error`, `mixed_sign_equal_error`, `mixed_sign_literal`,
  `mixed_sign_constant` and `unsigned_char_comparison` ports).
- A fold over a comparison, as `(xs < ...)` or `(xs == ...)`, is
  `comparison-fold`, since it compares the `bool` result of one comparison
  with the next element; upstream emits `cmp_less(xs,...)`, which does not
  compile, and `(xs == ...)`, which Clang rejects (`less_than_fold_error` and
  `equality_fold_error` ports).
- A division's zero check takes the type of everything before the operator,
  so `x / i / 0` with a `double x` divides a `double` and is not checked.
  Upstream takes the type of the operand just before it, `i`, and reports a
  division by zero. A literal 0 divisor of an integer numerator, as `x / 0`
  for an `int x`, is `division-by-zero` at translation;
  upstream reports it at run time. A fold over `/` or `%` checks each divisor of a left
  fold and the last of a binary right fold (`division_folds` port);
  upstream's check of `(... / xs)` does not compile. Nor is a division in a `requires` clause
  or a type, a constant or unevaluated, and an `as` there passes no source
  location; upstream checks it, and Clang cannot mangle the check's default
  source location in a template's signature (`signature_checks` port).
  An operand that converts to an integer is checked too: an enum or a class
  such as `std::atomic<int>` by the value it converts to once, which is the
  value divided by, and a `std::chrono::duration` of an integer against its
  `zero()`, unless the operands declare the operator, `/`, `%`, `/=` or
  `%=`, for themselves, and so is a subscript's index of such an enum or class,
  unless an `operator[]` takes that class itself; upstream checks only
  integer operands (`division_class_operands`, `division_declared_operators`
  and `subscript_declared_operator` ports) (`division_of_floating_quotient`,
  `division_by_zero_literal_error` and `division_by_atomic_zero` ports).
- A shift by an integer literal that is negative or not less than the
  width of the left operand's promoted type, as `x << 32` for an `int x`,
  is `shift-count`, and a call of a pure virtual function on `this` in a
  constructor or destructor is `pure-virtual-call`; upstream emits both,
  which are undefined behavior. Clang's other warnings of undefined
  behavior that happens whenever the code runs, on a Cpp2 line, are
  `undefined-behavior` warnings (LANGUAGE.md, Safety checks); upstream
  leaves them to the Cpp1 compiler's warnings (`shift_count_error` and
  `pure_virtual_call_error` ports).
- An operand of a division, a subscript or `type_of` that holds a comma
  outside parentheses, such as `f<a, b>()`, is parenthesized in its checking
  macro; upstream passes it as two macro arguments, which does not compile
  (`division_operand_with_template_arguments` port).
- A returned expression that refers into an object the function owns, a
  local or a `copy` or `move` parameter (its leading name, through member
  accesses, subscripts, calls, postfix operators, parentheses and `move`
  and `forward`, up to a postfix `*`), is rejected in a `-> forward T` or `-> forward_ref _`
  function, which always returns a reference; so is an `in` parameter there
  unless its type is one that `in` passes by reference, as a class. A `-> forward _` function or an expression
  body deduces by value or by reference from the returned expression's
  `decltype` (functions.md), so there the generated Cpp1 holds
  `static_assert(!std::is_reference_v<decltype(expr)>)` for a local or a
  `copy` or `move` parameter: `return i;` for a local `int i` returns a value,
  and so does `(copy x: int) = x`, since a returned parameter name is not
  moved there (Cpp1 moves it), while `(move s: std::string) = s`, a `std::string&&`, is
  rejected when the Cpp1 is compiled. An `in` parameter is the caller's
  object, or a copy whose `decltype` returns a value, so `(x) = x` and
  `(s: std::string) = s` are accepted. Upstream rejects every such return
  during translation, of a named function or a function expression, `in`
  parameters and the by-value `return i;` of
  `pure2-forward-return-diagnostics-error.cpp2` included. It checks the leading name of any postfix chain, so it
  accepts `return (s).x;` and rejects `return it*.second;`. A statement or
  range parameter other than `copy` refers into what its initializer or
  range does, and a `copy` one, one constructed from a list or a catch
  parameter is a local, as a typed `in` one is to a reference return, so
  `for v do (inout e) { return e; }` is accepted for an `inout v`. A local
  or parameter of a type visibly a reference refers into what its
  initializer does, or is the caller's object, so
  `r: cpp1_ref<int> = v[0]; return r;` and `(x: cpp1_ref<int>) -> forward int = x`
  are accepted too, and a call `f(v)` of a local `f` initialized with a
  function expression that captures nothing refers only into its arguments,
  as a call of a function does; upstream
  rejects every local name, a statement or range parameter included.
  `this` is never owned, so `(this) -> forward T = this;` and `= this.m;`
  are accepted as `= m;` is; upstream rejects `this` of an `in this`
  receiver. A `-> forward T` or `-> forward_ref _` return of a temporary is
  rejected: a list during translation, any other prvalue by a `static_assert`
  in the Cpp1 compile. Upstream rejects only a literal and a postfix `&` or
  `~`, and accepts `-> forward const int = x + 1;`, which returns a dangling
  reference (`forward_return_of_parenthesized_local_error`,
  `forward_return_of_temporary_error` and `forward_return_of_local_value`
  ports).
- A return of the address of a local or of an `in`, `copy` or `move`
  parameter, `return x&;`, or of a local holding one, `p := x&; return p;`,
  is `owned-address-return` in every function
  (`owned_address_return_error` port), unless the `in` parameter's type
  names a template parameter of the function, which takes it as `T const&`,
  or is a class, which `in` passes by reference: a standard string, container
  (`std::array` included), smart pointer, `std::optional`, `std::pair`, a
  standard view or the like, or a type declared here, in Cpp2 or by a Cpp1 `struct`,
  `class` or `union`, also by a typedef of its body, or a Cpp1 alias of
  one (`owned_address_returns` port). So is a return of a view of
  such an object from a function whose return type is a view type: of a
  standard string or container, `-> std::string_view = { s: std::string =
  "abc"; return s; }`, also through `std::string_view(s)` or a local view
  initialized with one, and of a part of one that is itself a string or
  container, `v[0]`, `v.front()`, `o.value()`, `o*` or `x.name`, also of
  a temporary that a call returns by value, `val().name`
  (`view_part_return_error` port). Upstream emits the dangling pointer or
  view (`address_of_local_returned_error` and `view_of_local_returned_error`
  ports).
- A use of a pointer, reference, view or iterator after a change that may
  invalidate what it refers into, as `std::cout << p*;` after
  `p := v[0]&; v.push_back(1);`, is `invalidated-view` when every path to
  the use made the change, `maybe-invalidated-view` when some path did,
  and `range-invalidated` for a change to the range of an enclosing `for`
  loop in its body, also in each instantiation of a template; upstream
  emits the use, which is undefined behavior. A change is decided by the
  default borrow rules for the standard library, markings, and the bodies
  Clang has of the callees; a report that rests only on assuming that a
  callee whose body is not seen changes what it takes by non-const
  reference is a warning that says so
  ([language/invalidated-view.md](language/invalidated-view.md)).
  `-no-invalidated-view` turns the family off (`borrow_after_push_back`,
  `iterator_after_insert_error` and `range_changed_in_loop_error` ports).
- A returned value that refers into an object that ends with the
  function, a local or a parameter taken by value, through a holder, as a
  returned `std::vector<*int>` given `x&` or a function expression calling
  one that captures `x&$`, is `escaping-borrow` (a direct `return x&;` is
  `owned-address-return`), as is such a value thrown outside every `try`
  block, as `throw(x&)`, and a store of such a borrow into an object that
  outlives the function, as `v.push_back(x&)` for an `inout v`, or a
  member, still there at the return, is `escaping-store`
  ([language/escaping-store.md](language/escaping-store.md));
  `-no-escaping-store` turns the latter off. Upstream emits both, and the
  borrow dangles (`borrow_returned_in_container_error` and
  `borrow_stored_in_parameter_error` ports).
- A pointer known to refer into an object of the program, as `x&`,
  `v.data()` or `o.get()`, given to a function that takes ownership of
  what it points to, as `a: std::unique_ptr<int> = (x&);`,
  `std::shared_ptr<int>(o.get())` or `std::free(x&)`, is `owned-borrow`;
  upstream emits it, and the object is freed twice or by the wrong owner
  (`unique_ptr_from_address_error` port).
- Converting an owner of a `D` to `std::unique_ptr<B>` with the default
  deleter, where the base `B` has no virtual destructor, as
  `b: std::unique_ptr<B> = new<D>();`, is `delete-through-base`; upstream
  emits it, and deleting the `D` as a `B` is undefined behavior
  (`delete_through_base_error` port).
- A definite last use of a local of a Cpp1 class that the runtime takes to
  own its data, but whose members Clang sees may refer, moved while a
  holder used later may point into it, is `unknown-holder-last-use`
  (LANGUAGE.md, Moves and last use); upstream moves it, and the holder
  dangles (`holder_moved_at_last_use_error` port).
- A function expression returned, or assigned where it outlives the
  function (`this.x`, an `out` or `inout` parameter, a named return value,
  a namespace object or a `static` local), also as the argument of a
  standard function wrapper it constructs, whose capture holds the address
  of such an object, `return :() = s&$*;`, or an iterator into one,
  `return :() = it$*;` for `it := v.begin();`, or views one, `return :() = w$;`
  for `w: std::string_view = s;`, is `dangling-capture`
  (`dangling_capture_error` port). Upstream emits the lambda, whose call
  reads the object after it ends (`capture_of_local_address_error` port).
- A namespace-scope object whose initializer reads one declared later,
  `a: int = b + 1;` before `b: int = f();`, is `use-before-initialization`,
  as a data member's default initializer is; upstream reads the object
  before it is initialized (`namespace_object_read_early_error` port).
- An object named `_` with a deduced type (`_ := f();`, `_: _ = f();`,
  `_: const _ = f();`) is `anonymous-object` in every scope, with upstream's
  message and at the name. Upstream gives that message for a local; it
  accepts a statement parameter `(_ := f())`, and at namespace and type scope
  reports only that the type is deduced. `_: T = f();` declares an unnamed
  object (`anonymous_deduced_statement_parameter_error` port).
- A pointer initialized or assigned from `nullptr`, an integer or `()` in
  grouping parentheses, `p = (nullptr);`, is rejected as without them, which
  upstream accepts, and so is a constant pointer, `p: *int == nullptr;`, which
  upstream emits as Cpp1 that does not compile. So is
  a value of type `std::nullptr_t` written as one, `std::nullptr_t()` or
  `decltype(nullptr)()`, which upstream accepts (`null_object_error` port)
  (`parenthesized_null_pointer_error`, `local_null_constant_error` and
  `nullptr_t_value_error` ports).
- An `@enum` enumerator `_;` is `enum-anonymous-enumerator`; upstream
  accepts it as an enumerator named `_` (`anonymous_enumerator_error` port).
- A type alias's value takes the checks of a declared type: `A: type ==
  int&;` and `y: decltype(x)& = x;` are `cpp1-reference-type`. Upstream
  rejects both as parse errors. A value that is not one type-id,
  `a: type == int = 3;` or `c: <T> type == 5;`, is `unexpected-type-token`,
  an object alias's value is checked as an initializer is in every scope, and
  a namespace alias's value that is not a namespace name is
  `invalid-namespace-alias`; upstream rejects these with parse errors
  ("';' expected at end of alias declaration"), except a template-id such as
  `std::vector<int>`, which it emits. A namespace
  alias that names a type or object or names itself through other aliases,
  a using-directive that names no namespace and a using-declaration of a
  namespace are errors, in every scope; upstream emits them for the Cpp1
  compiler to reject (`namespace_alias_cycle_error`,
  `using_namespace_kind_error` ports) (`alias_of_reference_type_error`,
  `namespace_alias_of_type_error` and `using_directive_of_type_error` ports).
- An object or `==` constant whose initializer names itself, `g: int = g + 1;`,
  is `own-initializer` in every scope, but its address `x&` and a
  compile-time mention are no use unless its type is deduced; upstream
  rejects every mention, only for a local object
  (`namespace_object_own_initializer_error` and `address_of_own_initializer`
  ports).
- A declaration name that is reserved in Cpp1 and outside the `cpp2_<name>`
  escape set, such as `mutable` or `__identifier__namespace`, is `cpp1-keyword-name`; upstream emits it
  as is or reports a parse error. An operator name declares only a function,
  so `operator+: type = { }`, `operator+ := 1;` or a parameter `operator+: int`
  is `operator-name`; upstream emits it. Such a keyword after `.` or `..`,
  `x.this()`, is an error, where upstream emits it. Names
  beginning with `__cpp2_` are reserved for the translator (`reserved-name`),
  and so is a declaration of `cpp2_<name>` for a name of the escape set,
  `cpp2_class`, which upstream lets collide with `__identifier__class`.
  A name in the escape set is spelled `cpp2_<name>` in using-declarations,
  using-directives and namespace aliases too; upstream emits `using and::or;`
  (`reserved_declaration_name_error` and `operator_named_object_error` ports).
- `_` in a template argument, `h: std::vector<_> = ();`, a template
  parameter's default type or a type alias, `U: type == _;`, is
  `nested-wildcard`; upstream emits `std::vector<_>`
  (`wildcard_in_template_argument_error` port).
- `static` on an alias is diagnosed; upstream drops it silently (#1093)
  (`static_alias_error` port).
- A `:=` initializer that assigns to a built-in type name, `my_int := i32 = 300`,
  is diagnosed with the `name: type = value` spelling; upstream emits invalid
  Cpp1 (#436) (`type_name_after_colon_equals_error` port).
- A `+` or `-` of a pointer and a name declared with a class type, such as
  `p + s` for a `std::string s` or `s := :std::string = "x"`, a local
  deduced from an interpolated literal, `s := "(x)$"`, or a construction of
  a standard string, container or view, `p + std::string(q)`, is an
  operator call, not pointer arithmetic; upstream rejects `p + s`. In
  `s + p + t`, the second `+` applies to `s + p`, not to `p`. A local
  of deduced type initialized with a value of written type has that type, so
  `p := :*int = x&;`, `p := unchecked_cast<*int>(v);` and
  `p := inspect x -> *int { ... };` are pointers and `p++` is rejected, as is
  arithmetic on such a value itself, `(p as *int) + 1`,
  `unchecked_cast<*int>(v)[0]` or `1 + (:*int = x&)`, and
  `f() + 1` for `f: () -> _ = x&;` and `p++` for `p: P` with
  `P: type == *int`; upstream accepts them. A pointer after `+`, `1 + p`, is
  pointer arithmetic after an integer literal or a name that is neither a
  pointer, of class type nor of a deduced type other than an integer,
  character or `bool` literal's, not after a call, a subscript or a member, so `name() + p` and
  `s + p` for a generic parameter `s` or a local `s := name()` concatenate a
  string; upstream checks no pointer after `+`. In a member function of a
  type with a base neither declared here nor dependent, an unqualified name
  that lookup finds outside the type may name a member of that base, so
  `second + 1` for a file-scope `second: *int` is not checked beside a
  `std::pair` base; upstream rejects it (`pointer_plus_class_object`,
  `integer_plus_pointer_error` and `increment_of_pointer_alias_error` ports).
- `[]`, `+`, `-`, `++` and `--` on a `*T` data member, named in a member
  function with or without `this.`, are pointer arithmetic, as on a `*T` local
  or parameter, as are they on a capture of a pointer, `p$` or `(p)$`, on a
  member of a captured `this$`, and on a member of a dereferenced pointer,
  `px*.p`. Upstream checks only locals and parameters
  (`pointer_member_arithmetic_error` port).
- A postfix `*` or `&` with whitespace before it and a prefix-looking
  operator after it, `a * -1`, `a * *p` or `x & -x`, is
  `misleading-postfix-spacing`. Upstream reads the same postfix operator
  (`(a*) - 1`) without a diagnostic (`spaced_postfix_star_error` port).
- A `*` or `&` before `...` is postfix, so `(xs * ...)` and
  `(1 * ... * xs)` are `misleading-postfix-spacing` and a fold over `*` is
  written `(... * xs)`. Upstream also reads the `*` as postfix but drops the
  parentheses, emitting `(*cpp2::impl::assert_not_null(xs))...`, which does
  not compile (`multiplication_fold_spacing_error` port).
- Arithmetic on any value of pointer type, as an address `x& + 1`, a call
  `f() + 1`, `(p) + 1` or `pp* + 1` for a `**int pp`, and in an instantiation
  of a template with a pointer type, is `pointer-arithmetic`; upstream checks
  only pointer objects (and of a call only `f()[i]`, `f()++` and `f()--`). `p += 1` and
  `p -= 1` on a pointer are `pointer-arithmetic` too, where upstream says
  "pointer assignment from null or integer". `args.argv[i]` in `main`, and
  `+` or `-` of an integer and the pointer a call of a function declared in
  Cpp1 returns, as `s.data() + n`, are `pointer-arithmetic`; upstream
  accepts them, and its regression test `pure2-main-args.cpp2` writes
  `args.argv[0]`, so it is rejected here. `unchecked_offset(p, n)` and
  `unchecked_difference(p, q)` write `p + n` and `p - q` of raw pointers, as
  upstream's `unchecked_subscript(p, i)` writes `p[i]`; upstream has
  neither. A class's iterator that the library makes a pointer, as
  `std::array<int, 3>::iterator` in libstdc++, is not one, so `it++` for
  `it := a.begin()` is accepted, as upstream does (`address_plus_integer_error`
  and `argv_subscript_error` ports).
- A `+` or `-` of a string literal or an array and an integer, as
  `"abc" + 1` or `"xyz" + 'c'`, is `pointer-arithmetic`; upstream accepts it.
  So are `p + 1`, `p[1]` and `p++` for a local deduced from a string
  literal, `p := "abc"`, and `p = nullptr` is `pointer-null-assignment`;
  upstream accepts them (`string_literal_plus_integer_error` port).
- An assignment of an integer literal that the target's integer type
  cannot hold, as `x = 300` for a `u8 x`, `c = 256` for a `char c`, `b = 2` for a `bool b` or `x = -1` for a `std::size_t x`,
  or of a floating-point literal to an integer type, as `x = 2.5` for an
  `int x`, or to a floating-point type that rounds it to infinity, as
  `f = 1e40` for a `float f`, is `narrowing-assignment`, and so is such a literal returned
  from a function with that result type, `return 300;` for `-> u8`, passed
  to a parameter of that type of the one function a call binds to, `f(300)` or `(300).f()`,
  or a parameter's default argument, `x: u8 = 300`, or converted by a call of
  the type, `u8(300)`, `int(2.7)`, `(300).u8()` or `float(1e40)`; upstream emits Cpp1's
  assignment, return, call or functional cast, which stores the truncated value.
  An implicit conversion of any floating-point value to an integer type by
  an assignment, a compound assignment, an argument or a return, as
  `i = d`, `i += d` or `v.push_back(d)` for a `std::vector<int>`, is
  `narrowing-assignment` too, as `i: int = d` is rejected in both; upstream
  emits the conversion, which drops the fraction and is undefined behavior
  for a value out of range (`literal_out_of_range_assignment_error`,
  `literal_out_of_range_return_error` and `floating_argument_to_integer_error`
  ports).
- A pointer in grouping parentheses, `(p) + 1`, is checked as the
  pointer name is; upstream does not check it
  (`parenthesized_pointer_arithmetic_error` port).
- A fundamental type name as an operand, as `double` in `v is int | double`,
  a whole value, as in `x := int;`, a call's argument, as in `g(int)` but
  not `sizeof(int)`, or parenthesized, as in `is (int)`, is
  `type-after-is` or `type-as-operand`; upstream emits Cpp1 that does not
  compile (`fundamental_type_as_value_error` and `type_after_is_error` ports).
- A Cpp1 declaration with a declarator, as `S* p;`, `int* p = nullptr;` or
  `std::string& r = s;`, is `cpp1-declaration` (see LANGUAGE.md "Cpp1
  declarations"), also as the statements `a * b;` and `a * b = c;`, which
  Cpp1 reads as declarations when `a` is a type; upstream emits them, so a
  Cpp1 pointer or reference is declared (`cpp1_pointer_declaration_error` port).
- A name after `is` that names an object, a parameter, a value template
  parameter, an enumerator or a function declared here, also on a Cpp1 line, as `y` in `x is y`, is `value-after-is`, which
  suggests `x is (y)`; upstream emits `is<y>(x)`, which does not compile
  (`object_after_is_error` port).
- A name where a declaration's type is written, outside template
  arguments, that finds a function or an object declared here, as `point`
  in `at: (this) -> point` where the type declares a member function
  `point` that hides a type `point`, is `value-as-type`; upstream emits it,
  which does not compile (`function_named_as_type_error` port).
- A type template's parameter named as a member of a base that is declared
  here and not dependent, `T` in `X: <T> type = { this: B = (); }` for a `B`
  with a member `T`, is `base-member-hides-template-parameter`: Cpp1 finds
  the base's member, which hides the parameter in the type, where Cpp2
  reads the parameter. Upstream emits it, so `-> int = T` returns the
  member's value (`base_member_hides_template_parameter_error` port)
  (`base_member_named_as_template_parameter_error` port).
- Template arguments after a name that names an object, a parameter or a
  statement parameter, as `a<b>(c)` for a local `a` or `N::v<1>(2)`, are
  `object-template-arguments`; upstream emits `a<b>(c)`, which Cpp1 reads as
  the comparisons `(a < b) > (c)`. When the object holds a generic function
  expression, `l := :<T> (x: T) -> T = x + 1;`, or its declared type is a
  type declared here with an `operator()` template, a type not declared
  here or a type parameter, `l<int>(2)` is
  `l.template operator()<int>(2)` (`generic_function_object_call` port);
  upstream's `l<int>(2)` does not compile
  (`template_arguments_after_object_error` and
  `generic_function_object_template_arguments` ports).
- An `inspect` result type that is deduced (`-> _`, `-> *const _`) or `void`
  is diagnosed, since each value converts to it; upstream emits Cpp1 that does
  not compile (`inspect_deduced_result_error` port).
- A `_` or `auto` in the type-id after `is` or `as`, other than a whole
  `is _`, is `deduced-type-operand`; upstream also rejects `as _` and `as *_`,
  but `x is *_` is `true` there, and it emits Cpp1 that does not compile for
  `x is std::vector<_>` and `x as auto` (`is_deduced_pointer_error` and
  `is_deduced_template_argument_error` ports).
- An `inspect` alternative after an unguarded `is _` can never be chosen and
  is `unreachable-alternative`; upstream emits Cpp1 that does not compile.
  So is one whose pattern is spelled as an earlier unguarded alternative's,
  as a second `is 1` or `is int`, which upstream emits
  (`repeated_inspect_alternative_error` and `alternative_after_wildcard_error`
  ports).
- `__identifier__1` is a lexical error; upstream emits the Cpp1 name `1`
  (`identifier_escape_of_number_error` port).
- A conversion function `operator T: ...` is `conversion-function`, pointing to
  a named function or `operator=: (implicit out this, ...)`. Upstream passes a
  namespace-scope one through as Cpp1 (`conversion_operator_error` port).
- `operator new`, `operator new[]`, `operator delete`, `operator co_await` and
  a literal operator `operator "" _x` are `unsupported-operator`; they belong
  in Cpp1 code. Upstream gives generic errors, or passes a namespace-scope
  literal operator through as Cpp1 (`literal_operator_error` and
  `operator_new_error` ports).
- `throw()`, `throw(a, b)`, `throw((a, b))` and `throw(())` are
  `invalid-throw`. Upstream emits `throw()`, the Cpp1 comma expressions
  `throw(a, b)` and `throw((a, b))`, and `throw({})`
  (`throw_without_value_error` and `throw_list_error` ports).
- An operator after `throw(value)`, as in `throw(a) + b;` or
  `throw(e).what();`, is `throw-operand`; upstream emits the Cpp1
  `throw (a) + b`, which throws `a + b`, and applies a postfix operator to
  the throw, which does not compile (`operator_after_throw_error` port).
- A declared type, parameter type, return type or alias value written as a
  Cpp1 declarator (`p: int* = x&;`, `-> int*`, `x: int const = 1;`) is
  `cpp1-declarator`, with the Cpp2 spelling. Upstream reports a missing `;`
  or an unexpected token (`cpp1_declarator_type_error` port).
- A Cpp1 declarator in a template argument (`T const`, `T&&`, `int*`,
  `const char*`) is `cpp1-declarator-in-template-argument`, with the Cpp2
  spelling, and one ending in a postfix `*`, `T*`, is
  `postfix-star-in-template-argument`, suggesting `*T` or `(T*)`. Upstream
  lowers `std::vector<int*>` to `*cpp2::impl::assert_not_null(int)`. So is
  a Cpp1 function type with a reference parameter whose result is a
  fundamental type, a type declared here or a `std` name, as
  `std::function<void(int&)>`, with the Cpp2 function type
  `(inout a: int) -> void`; upstream emits a reference to `void`. A call
  of another name, `g(x&)`, takes an address
  (`cpp1_pointer_template_argument_error` and
  `cpp1_function_type_argument_error` ports).
- A list `(a, b)` used as an operand, argument, condition or index, including
  a Cpp1 comma fold `(e, ...)`, is `comma-operator`; upstream emits the Cpp1
  comma operator. See also nested lists below (`list_as_operand_error` port).
- An operator, call or member access after a pack expansion, `xs... is int`
  or `xs... + 1`, is `expansion-operand`, and a parenthesized expansion
  `(xs...)` as an operand or argument is `comma-operator`; upstream emits
  them, so `xs... is int` passes every element to one `is` test and the
  rest do not compile. `f(xs as long...)` expands `xs as long`, which
  upstream rejects.
  A binary operand of a
  fold, `(xs > 0 && ...)`, is `fold-operand`; upstream emits it, which
  compiles only where it lowers the operand to a call, as a comparison
  (`pack_expansion_is_error`, `fold_of_comparisons_error` and
  `expansion_with_as` ports).
- An empty list `()` is a value where a list is, and as an argument; as an
  operand, condition or index (`1 + ()`, `x is ()`, `if ()`) it is
  `empty-list`, and so are an empty `for` range, `for ()`, and an argument
  of `x.f(...)`. Upstream emits `()`, `{ }` for a `for` range, or
  `CPP2_UFCS(f)(x, {})`, which do not compile (`empty_list_in_addition_error`
  and `empty_for_range_error` ports).
- A function that deduces its return type cannot return a list:
  `f: () -> _ = (1, 2);`, `f: () = ();` and `return (xs...);` there are
  `deduced-return-list`. Upstream emits the comma operator `return 1, 2;`,
  `return ;` for `f: () = ();`, and `return xs...;`, which does not
  compile. Likewise an object, alias, parameter or statement parameter whose
  type is deduced cannot be initialized by a list: `b := ();` and
  `g: (x: _ = ())` are `deduced-list`, and so is a `for` range list with an
  item that is a list, `for ((1, 2), (3, 4))`. Upstream emits `auto b {};`,
  `auto const& x = {}` and a range that does not deduce, which do not
  compile (`deduced_return_of_list_error` and `deduced_object_from_list_error`
  ports).
- A loop's `next` clause may be a list, `next (a += 1, b++)`, whose items
  run in order as Cpp1 statements; upstream emits the Cpp1 comma operator,
  which an overloaded `operator,` takes over. A second clause,
  `next i++ next j++`, is `next-clause-list` (`next_clause_list` port).
- A range whose last bound is a range, `1 ..< 3 ..< 5`, is
  `chained-range`, a pack expansion statement `xs...;` is
  `expansion-statement`, and an expansion that ends a value, `a := xs...;`,
  `_ = xs...;`, `if xs...` or `pre(xs...)`, is `expansion-value`; upstream
  emits each (`range_of_range_error`, `expansion_statement_error` and
  `expansion_as_value_error` ports).
- A function parameter pack before another parameter is
  `parameter-pack-position`; upstream emits it, and Cpp1 deduces it empty
  (`parameter_pack_not_last_error` port).
- A `(` on a line after the `;` that ends a function expression's
  expression body, as `(g(x));` after `f := :() -> int = 1;`, is
  `function-expression-call`; upstream calls the function expression
  (`parenthesis_after_function_expression_error` port).
- A `..` spaced on its line, or one after a number, as `a .. b` or `1..f()`, is
  `range-dots`, since a range is `..<` or `..=`; upstream emits a member
  access, which does not compile (`spaced_member_dots_error` port).

## Different semantics

### Last use and move

cppfrontier follows upstream's backward scan for definite last uses, with
these differences.

- A definite last use passed to a function of this file whose every
  candidate takes it in an `inout` parameter other than a virtual
  function's `this` is `inout-last-use`, as is one passed to a constructor
  of a type of this file (`T(x)`, `v: T = x`, `v = x`), or to an operator
  function of this file (`a(x)`, `a[i]`, `a << x`, `-a`, `a*`), unless one
  returns a reference, through which the value may be read, and a `move this`
  receiver passed to its `inout this` member `f()`, since the moved argument does not bind
  and the value the call leaves would be discarded. Upstream
  reports this only for a UFCS call, as a static assertion in the Cpp1
  compile, and otherwise leaves a Cpp1 binding error. In a destructor such
  a last use of `this` or a member is not moved, since the call is made
  for its effect, as `shutdown()`; upstream moves it
  (`inout_argument_discarded_error` port).

- A definite last use must be the only use of the name in its statement
  (functions.md: "a single use of that name"), so `f(x, x)`,
  `x.substr(x.size())` and `v[v[0]]` move nothing. Upstream moves the
  textually last mention unless a binary operator separates them
  (`last_use_twice_in_call` port).
- A whole argument of a call of a function of `std::ranges` other than a
  view type `std::ranges::X_view` is not moved: the algorithm only reads or
  rearranges its range, and given an rvalue range returns
  `std::ranges::dangling` for an iterator into it, so upstream's
  `std::ranges::max_element(v)*` at `v`'s last use does not compile
  (`ranges_argument_last_use` port).
- A whole argument that a call binds to an lvalue reference parameter, and
  that makes the call ill-formed when moved, is not moved: Clang's decision
  round finds it, as LANGUAGE.md "Reference parameters" describes, so
  `bump(n)` for `void bump(int& n);`, `std::exchange(s, x)`,
  `std::swap(x, y)`, `std::tie(i, j)`, `std::ref(k)`, a member `swap` and
  the expected value of `compare_exchange_strong` compile; with
  `-translate-only` it is one the translator knows to bind a non-const
  lvalue reference, as that section lists. Upstream moves it, which the
  Cpp1 compiler rejects (`lvalue_reference_parameter_last_use` port)
  (`swap_last_use` port).
- `copy x` marks an argument, a parenthesized value or a receiver that is
  copied, also at the last use of `x` (`copy_marker` port); upstream has no
  spelling for it. A last use that can only be copied is `last-use-copied`,
  where upstream's move does not compile (`last_use_copied_error` port), and
  a written `move x` that copies is the warning `move-copies`, where upstream
  copies without a diagnostic (`move_copies_warning` port).
- A whole argument that a candidate binds to a parameter of a holder
  type other than its own, `h(v)` for `h: (z: std::span<int>)`, is not moved; upstream moves
  `v`, which does not convert to a `std::span<int>`
  (`view_parameter_argument` port). Nor is a name a standard lock is
  constructed from, `std::unique_lock(m)` or `lk := std::lock_guard<M>(m)`
  for a template parameter `M`, which upstream forwards and no lock
  constructor takes (`dependent_lock_last_use` port).
- No mention in the operand of a postfix `&`, `++` or `--` is moved, nor
  is one `inout-last-use`, since the operand may refer into it, as
  `o.value()&` and `std::get<0>(t)&` do; nor is one in an assignment target,
  `get(a) = 5` or `a[0] = 5`.
  Upstream moves the mentions in a call of the operand, which then has no
  address (`address_of_part_last_use` port).
- A mention in a compile-time context (`sizeof`, `sizeof...`, `alignof`,
  `decltype`, `noexcept`, a requires-expression or a template argument list) is
  not a use and is never moved; upstream moves inside it, as in
  `h<cpp2::move(x)>()` and `sizeof(cpp2::move(x))` (`decltype_operand_last_use`
  port).
- Postconditions are checked after a `return` statement's value is
  computed, as contracts.md says, so they see the effects of
  `return take(v);` and are not checked when the value throws; upstream
  checks them before the value is computed, though after an expression
  body's. A violation handler may throw from a check after the value is
  computed; upstream's guard checks there in a `noexcept` destructor, so such
  a handler calls `std::terminate` in an expression body. What a handler
  throws from a check at a `return` inside a `try` leaves the function; in
  upstream the `try`'s own handlers catch it (`postcondition_after_return_value`
  port).
- A postcondition may read a named return value that the body initializes;
  upstream reports it as used before it was initialized
  (`postcondition_reads_deferred_result` port).
- A `==` function's contracts can be checked in a constant evaluation, where
  a violation makes it not a constant expression; upstream's checks read the
  contract group, which a constant evaluation cannot, so such a function
  with contracts is never a constant expression
  (`constexpr_function_precondition` port).
- A parameter mentioned in a postcondition, its group and flags included, is
  never moved by its last mention in the body, since the postcondition uses it later, nor a member of
  a `move this` receiver when a postcondition mentions a member, and `return s;`
  checks the postconditions before Cpp1 moves `s` into the result, as
  `return (s);` does before it moves `s` into `T{s}`; upstream
  moves it in the body, so the postcondition sees a moved-from value, as it
  does for an expression body `= s;`, and a constructor's capture `s$` or
  `that.m$` copies the value its member initializers moved from
  (`postcondition_parameter_last_use` port).
- An `unevaluated` contract is only parsed: what it mentions is not a read
  or a use, so it may name an `out` parameter or an uninitialized local and
  does not keep an earlier mention from being a last use; upstream reports
  its uninitialized reads (`unevaluated_contract_uninitialized` port).
- A mention in an `assert` statement is a use but is never moved, so whether an
  earlier statement moves does not depend on contract checking; upstream moves
  inside the assertion (`assert_last_use` port).
- A `static` local outlives the call, so no mention of it is a definite last
  use; upstream moves it at its last mention, and the next call sees it
  moved from (`static_local_second_call` port).
- A local, or a `copy` or `move` parameter, whose declared type is not
  visibly an object type (a fundamental type, a pointer, or a type of this
  translation unit) may be a Cpp1 reference, as `std::vector<T>::reference`
  is, so it is forwarded at its definite last use, `CPP2_FORWARD(x)`. That
  moves an object, as `cpp2::move(x)` does, and leaves a reference alone;
  upstream moves it, which empties the object a reference refers to. Locals
  of types such as `std::string` are therefore spelled `CPP2_FORWARD(s)` in
  the Cpp1 (`vector_reference_last_use` port).
- The mentions of a name in the values of different alternatives of one
  inspect are each a definite last use, since only one is evaluated;
  upstream moves neither, so `is 1 = take(s); is _ = s;` does not compile
  when `take` takes a `move` parameter (`inspect_alternatives_last_use` port).
- In a loop, a mention in an inspect alternative after a function expression
  pattern, `is (:(q) = q < 9;) = s.ssize();`, keeps an earlier mention of
  `s` from being its last use; upstream does not see it and moves `s` there,
  so the alternative reads a moved-from object
  (`inspect_predicate_loop_last_use` port).
- An `inout` statement parameter's initializer is never moved; upstream emits
  the ill-formed `auto& t{cpp2::move(x)}` (`inout_statement_parameter_last_use`
  port).
- A mention of an `in`, `inout` or `forward` statement parameter, or of a
  local or statement parameter whose type is visibly a reference or a
  holder type (a standard view or `std::reference_wrapper`, a standard
  regular expression result, as `std::smatch`, which
  `std::regex_search(s, m, re)` sets to refer to `s`, a type of this
  program or a class a Cpp1 line declares, also nested in a class, with a
  data member or base that is a pointer, a reference, of a holder type or
  a `decltype`, `r: rec = (s, 1);` for
  `rec: @struct type = { name: std::string_view; n: int; }` or
  `struct rec { std::string_view name; int n; };`, or a class template with one among its
  arguments, `std::pair<std::string_view, int>`), or
  whose whole initializer is a call whose known result type is a pointer
  or one of these (`w := first_word(s);`), or whose whole initializer
  constructs one, a reference holder or a range
  adaptor's view (`r: cpp1_ref<T> = s;`,
  `(copy r: cpp1_ref<T> = s)`, `v: std::string_view = s;`,
  `v := std::string_view(s);`, `w := s | std::views::reverse;`, `h := std::span(s).first(2);`,
  `r := std::ref(s);`, `t := std::tie(s, n);`), is a use
  of the names its initializer mentions, so `(x := s) { sink(s); look(x); }`
  does not move `s`; upstream moves it, and `look(x)` reads a moved-from
  value. So is a mention of one whose initializer takes an address, of the
  names it takes the address of (`s&` or `std::addressof(s)`, whose argument
  upstream moves at a last use, which does not compile): `p := s&; sink(s); look(p*);` does not move
  `s`, where upstream's `p*` reads a moved-from value, and of one whose
  initializer holds an iterator or pointer into a standard string or
  container, an object of a class of this program or a smart pointer's object (`raw := p.get();`), `it := v.begin(); sink(v); look(it*);`, where upstream's `it*`
  reads the destroyed parameter's elements, or a call of a function of
  `std::ranges`, `it := std::ranges::find(v, x); sink(v); look(it*);`, or
  a call of a function of this program, or of one a Cpp1 line declares,
  also a member function of a Cpp1 class, `v := p.name();`,
  that returns a pointer, a holder type or a container's iterator, also
  through an alias, or of one of this program whose deduced
  return `-> _` returns one, `w := first_word(s); sink(s); look(w);`, or
  of a call of any member on an object of a type the translator cannot
  see, `h := o.view();` for a template parameter `o`
  (`unseen_member_last_use` port), and of a copy of any of these,
  `q := p;`, `w := v;`, `q := p + 1;`, `j := std::next(it);` or
  `word := rest.substr(0, 4);`, or of a part of one, `first := views[0];`,
  `n := r.name;`, `v := b.v;` of an `hbox<T>` or `v := vh as decltype(w);`,
  or of a value of a known holder type,
  `v := o.value_or(s);`, `v := inspect b -> std::string_view { ... };` or
  `v := inspect b -> decltype(w) { is true = w; is _ = x; };`,
  also as a list
  element, a call argument or a capture, `h: holder = (w, 1);`,
  `p := std::pair(w, 1);` or `f := :() = w$.size();`, or of a local
  container that a standard inserting member was given one,
  `c.push_back(w);`, or given any argument when its elements are standard
  views, `views.emplace_back(s);` (`holder_argument_last_use` port), or of
  a local assigned one, also as a member or element,
  `p: *int; p = v.data(); sink(v); look(p*);`, `h.at = v.data();`,
  `views.at(0) = s;` or `h.v = s;` for a view member `v`, or a key
  `m[s] = 1;` or `n := m[s];` of a map of views (`element_holder_last_use`
  and `holder_gaps_last_use` ports), or
  of a local holder or pointer that a call passes `out` or `inout`, also
  as the receiver, `head(s, out sv);`, `repoint(s, sv);` or `h.set(s);`,
  or of a local of any type passed to `std::swap`, `std::exchange` or a
  member `swap` with one, or that an
  operator function of this program takes `inout`, `h << s;`, or that a
  compound assignment assigns, `h += s;`, or of a local a part of which a
  standard inserting member was given one, `o.items.push_back(s);`, also
  through a smart pointer or a local pointer to it, `p*.push_back(s);`, or
  that an `inout` statement parameter or range `for` parameter names and
  is given one, `(inout r := views) { r.push_back(s); }`
  (`out_holder_last_use`, `holder_type_last_use` and
  `holder_write_forms_last_use` ports), of the names
  that one refers to, but not of a number such a value reads by value, of
  a pointer it copies, or of a local of its own class type it copies,
  `y := x`, or that a call takes `copy` or `move` as its own type
  (`holder_copy_last_use` port). Passing such a name, whole or as a member
  path `o.text`, to a `move` parameter at a mention that would be its last
  use but for the holder, used later or in the same statement, is then
  `move-argument-held`, where upstream moves
  it (`move_argument_held_error` and `held_move_argument_last_use` ports),
  and passing a local of a move-only type there to a callee that may copy
  it is `move-only-held` (`move_only_held_error` port). So is a
  mention of a
  range `for` loop's parameter other than a `copy` one, of the names its
  range mentions, which matters where a mention before a `return` in the
  loop is a last use, below (`iterator_holder_last_use`,
  `in_statement_parameter_last_use`, `view_member_holder_last_use` and
  `move_argument_pointer_held_error` ports).
- The last mention before a `return`, `throw`, `break` or `continue` that
  leaves the name's scope is a definite last use, as is one before a `break`
  of a loop the name outlives when no mention follows the loop on that path,
  and so is a `catch` handler's last mention; upstream moves none of them. A mention in a `catch`
  handler blocks moves in its `try` block, where upstream moves anyway
  (`last_use_before_return` and `catch_mention_last_use` ports).
- A returned name, `return x;` or an expression body that is just `x`, of an
  initialized local, a `copy` or `move` parameter, or a statement or range
  parameter that is not `forward`, is left to Cpp1's implicit move: `return x;` where upstream writes `return cpp2::move(x);`. Where the
  return type is `decltype(auto)`, `cpp2::move(x)` would return a reference
  to `x`.
- A mention inside a fold, or inside the operand of a pack expansion `x...`,
  may be evaluated more than once, so it is never moved, like a mention in a
  loop body (#1279). Another argument beside the expansion, `x` in
  `f(x, ys...)`, may still be moved (`fold_expression_last_use` port).
- A capture `x$` is not moved when its statement mentions `x` elsewhere, and
  no other mention is moved beside a capture of `x`, since their evaluation
  order is unspecified. Upstream moves the capture in
  `both(x, :() = x$;)` (`capture_beside_argument_last_use` port).
- A name has no meaning of its own: a local whose name begins with `guard`
  is moved at its last use as any other is, and an object that must stay
  until its scope ends is a `cpp2::guard` or `const` (`guard_object` port).
  Upstream never moves a local with such a name, and has no `cpp2::guard`
  (`guard_name` port).
- A local or statement parameter of a standard lock type
  (`std::unique_lock`, `std::shared_lock`, `std::lock_guard`,
  `std::scoped_lock`) is never moved at its last use
  (`lock_local_last_use` port), so `cv.wait(lock, pred)` compiles; upstream
  moves it, which the Cpp1 compiler rejects. Nor is a local or statement
  parameter of a standard type that can be neither copied nor moved, as a
  mutex, condition variable, `std::atomic` or `std::latch`, or a
  `std::array` or `std::optional` of one, nor such a
  member or a lock member at its last mention in a `move this` function
  (`immovable_local_last_use` port), so `lock: std::unique_lock<std::mutex>
  = (m);` at the last use of `m` compiles; upstream moves it, which the
  Cpp1 compiler rejects (`lock_last_use` port).
- The last use of `v` in `r := std::span(v);`, or in `w: box = (v);` for a
  member `items: std::span<int>`, is not moved, since a span of elements that
  may be written takes no rvalue container; upstream moves it, which does
  not compile (`span_argument_last_use` and `span_member_last_use` ports).
- Generated `@struct`-style constructors are not rewritten for last use;
  upstream forwards `a_` there.
- In a `move this` member function, a nested type, a type alias, an `==`
  member or a function with no overload that has `this` is not part of the object, so a
  mention of one is not a use of `this` and is not moved; upstream emits
  `cpp2::move(*this).inner()`, which does not compile. The last mention of
  an inherited member moves it, a template base's member included,
  which upstream does not. When a function expression there names a member, which
  it reads through the `this` it captures by reference, no member is moved;
  upstream moves the member at its last mention outside the function
  expression, which then reads a moved-from value. A statement that uses
  the object itself, `this` or `this$`, or calls a member function, beside
  another use of the object moves neither; upstream moves `s` in
  `combine(this, s)`, which may copy the object after the move
  (`move_this_nested_type`, `move_this_member_in_lambda` and
  `move_this_inherited_member` ports).
- In a function with a `move that` parameter, `that` is an ordinary `move`
  parameter: only its definite last use moves (`cpp2::move(that).m`).
  Upstream moves at every mention of `that`, so `that.id = 0;` assigns to an
  rvalue and a member read twice is moved twice. Generated memberwise defaults
  move, as a Cpp1 defaulted move does, unless the function also reads that
  part of `that`; a written `Base = that;` moves the base, as upstream's does
  (`move_that_member_twice` port).
- A constructor or assignment from a deduced `x: _`, or from a pack
  `xs...: _` given one argument, takes no value of its own type or of a
  type derived from it, so `b: X = a;` copies a non-const lvalue `a`, or an
  `a` of a derived type, with `(out this, that)`.
  Upstream's `(out this, forward x: _)` is a better match for it, so it takes
  over the copy (`deduced_constructor_copy` port).
- A copy constructor gives no assignments when a Cpp2 base has none, as a
  `@polymorphic_base`, a type that writes its copy and move constructors
  (`base_copy_constructible_only` port) or a `@struct` with a `const` member
  or a base or member of such a type (`base_const_member_copy_only` port), so the type is copy constructible
  only, and a written assignment that would assign that base, other than
  a move assignment of a base that has one (`base_move_only_assignment`
  port), or a metafunction such as `@value` that would generate one, is
  `generated-assignment-member` (`base_without_assignment_error` port).
  Upstream generates the assignments, which call the base's deleted
  `operator=`, so the Cpp1 does not compile (`base_without_assignment_copy`
  port).
- A function that matches a virtual function of a Cpp2 base must say
  `override` (`missing-override`), also one declared `virtual`, and one that matches a `final` function
  is an error (`final_function_hidden_error` port). Upstream lets a
  `(virtual this)` one override silently, as Cpp1 does, emits a `(this)` one
  `const&`, which hides the base's, and lets one hide a final function
  (`hidden_virtual_function_error` and `virtual_redeclaration_error` ports).
- The copy and move functions a metafunction generates memberwise are
  `= default`, so they are constexpr where the members' are and a constant
  can copy a `@value` (`generated_copy_constexpr` port), and they copy a
  virtual base of Cpp1 bases (`cpp1_virtual_base_copy` port). Upstream
  defines them memberwise, not constexpr, so its copy constructor
  default-initializes such a base (`generated_copy_constant` port).

### Initialization

- An object initialized by one value of its own type is a copy of it:
  `w := v` is `auto w = v;` and `x: T = v` is
  `T x = cpp2::impl::braced<T>(v);`, which is `T(v)` for a `v` of type `T`
  and `T{v}` otherwise (a `v` of a class derived from `T` is copied as a `T`),
  for locals, statement parameters, namespace objects,
  members' default initializers, constructors' member initializers, default
  arguments, returned `(v)` and `:T = v`, where `T` may have an
  initializer_list constructor, such as `std::vector<std::any>`; a type the
  translator cannot tell has one, such as a Cpp1 alias or class, keeps
  `T{v}` (LANGUAGE.md "One initializer"). A `:T = v` or an inspect value of
  a `T` that may be a reference, `cpp1_ref<U>`, `cpp1_rvalue_ref<U>` or a
  type template parameter that a `forward` parameter deduces, is
  `cpp2::impl::braced<T>(v)`, which binds `v`; upstream's `T{v}` does not
  compile in GCC for an lvalue reference and binds a copy of `v` for an
  rvalue reference (`inspect_reference_result` port). A returned constant
  `(x)` of such a type, a `decltype` type or a type parameter, also an
  enclosing type's, is
  `cpp2::impl::braced_constant<T>{x}`, which binds a reference to `x` and is
  `T{x}` for another type (`return_constant_reference` port). Upstream emits `auto w {v};` and
  `T x {v};`, which for `v: std::vector<std::any>` make a one-element vector
  holding `v`, a bug. An assignment `w = (v)` is
  `w = v`, which upstream emits as `w = {v};`, and `w = (a, b)` or `w = ()` is
  `w = CPP2_TYPEOF(w){a, b}`, so `()` assigns the default value, where
  upstream's `w = {}` may assign what `{}` converts to. `unique.new<T>(v)`, `shared.new<T>(v)` and
  `new<T>(v)` construct `T(v)` from such a `v` for every `T`, where upstream's
  runtime constructs `T{v}` (`copy_vector_of_any` and `unique_new_vector_of_any`
  ports).
- A constructor checks its preconditions before its member initializers
  evaluate any value, a member's declared initializer included, and an
  assignment before it assigns the members, so
  `pre(!n.empty())` reads the argument that `name = n;` then moves; when
  one names `this` or a base's data member, or calls a member function
  with `this`, in its group too (`pre<this>`), they are all checked, in
  order, after the bases, before the data members, and a base's initializer
  does not move a parameter they read (`constructor_precondition_after_bases`).
  Upstream checks them in the body, after the member initializers
  (`constructor_precondition_before_members` port).
- A function checks its preconditions before its named return values'
  initializers run, `-> (r: int = mk(x)) pre(x > 0)`; upstream initializes
  them first, so `mk` runs with the argument the precondition rejects
  (`precondition_before_named_return` port).
- An assignment takes its postconditions' `$` captures before it assigns the
  members, so `post(count == count$ + x)` reads the value on entry; a
  constructor's member initializers do not move a parameter or a member of
  `that` that a capture names. Upstream takes the captures after the members
  are set, and reads a moved-from value (`assignment_postcondition_capture`
  port).
- A branch that leaves by `return`, `throw`, `break` or `continue` does not
  join the merge after its `if`: `if c { x = 1; return; } x = 2;` is
  accepted, and `if c { return; } x = 2;` is rejected for an `out` parameter
  or named return value. Upstream ignores `return` here, so it accepts the
  latter with the value uninitialized. A call of a function known not to
  return, `static_assert(false)` and a `while true` loop that no `break`
  leaves end a path as `throw` does (LANGUAGE.md, "Every path returns a
  value"), so a branch `else { static_assert(false); }`
  of an `if constexpr` need not initialize; upstream rejects that. Any other
  call joins (`return_before_initialization_error` and
  `static_assert_branch_uninitialized` ports).
- A path that ends in `throw` needs nothing initialized, so
  `f: (out x: int) = { throw(1); }` is accepted; upstream rejects it
  (`out_parameter_throw` port).
- A function whose result type is written and whose body returns a value,
  or whose result type is visibly not `void` (LANGUAGE.md, Returns), must
  return on every path (`missing-return`, "not every path returns a
  value"); upstream emits a function that falls off its end. Another body
  with no `return` of a value and a deduced function are not checked
  (`falls_off_end_error` port).
- An assignment to a name in grouping parentheses, `(x) = v`, initializes
  or assigns it as `x = v` does (`deferred_grouped_target` port); upstream
  rejects the statement (`grouped_assignment_target` port).
- An argument for an `out` parameter without `out`, `init(a)`, is
  `unmarked-out-argument`, which says to write `init(out a)`, as is the
  receiver of `a.init()`; upstream accepts it and emits a conversion to
  `out<T>` that does not compile (`unmarked_out_argument_error` port).
- An `out` argument that applies an operator other than a postfix one,
  `f(out y + 1)`, is `out-argument`; upstream emits `cpp2::impl::out(&y + 1)`,
  which passes the address one past `y` (`out_argument_operator_error` port).
- A temporary passed `inout`, `this` too, as `builder().with_name(s)` for
  `with_name: (inout this, s: std::string)`, is `inout-temporary`, or
  `argument-not-lvalue` from the typed check;
  upstream emits a call that does not compile, a binding of a non-const
  reference to an rvalue or its UFCS macro's static assertion that the
  call discards a modified value (`inout_temporary_argument_error` port).
- An `out` argument initializes only where it is evaluated on every path. One
  after `&&` or `||` or in one inspect alternative does not, and a later use
  is reported as a use before initialization with a note, except in the
  branch of an `if` where the condition's outcome means it was evaluated, as
  in `if !ok || !parse(out n) { return; } use(n);`; upstream counts it as
  initializing everywhere (`out_argument_after_and_error` port).
- Within one expression, an `out` argument initializes only the reads that
  C++17 sequences after it: the later operands of `<<`, `>>`, `&&` and `||`,
  the later elements of a list, an assignment's left operand, and the
  alternatives of an `inspect` after its subject, including after an
  operand that passes `out` arguments on every path through it (one in
  each alternative of an inspect) or on the outcome the read needs
  (`(ok && p(out n)) && n > 5`), so `v[i] = init(out i);` is accepted, and `_ = init(out a) + a;` and
  `g(init(out a), a)`, whose operands are unsequenced, are rejected.
  An assignment `x = init(out x);` assigns the object that its `out`
  argument initialized.
  Upstream follows the text, accepting a read after the `out` argument and
  rejecting one before it, and emits `x.construct(init(cpp2::impl::out(&x.value())))`,
  which reads `x` uninitialized. The declaration order of locals initialized by
  one expression is checked in the evaluation order too, so `a = f(out b);`
  with `a` declared first is rejected and with `b` declared first is
  accepted; upstream does the reverse (`out_argument_unsequenced_error` and
  `out_argument_index` ports).
- A local that the last statement on each path through a `try` block
  initializes may be initialized in a `catch` handler,
  `try { n = f(); } catch (_) { n = -1; }`;
  upstream emits a handler assignment that does not compile
  (`catch_initializes_local` port).
- A loop may initialize a local declared outside it where no path from there
  reaches the next iteration, `while true { if c { s = 1; break; } }`;
  upstream rejects every initialization in a loop
  (`loop_initializes_local` port).
- A local named like an uninitialized local of the same function is accepted
  and does not initialize the outer one, since lookup tells the two apart;
  upstream rejects it (`shadow_uninitialized_local` port).

### Other rules

- A using-declaration in a type, `using Base::f;`, is public; upstream makes
  it private. `using Base::operator=;` inherits Base's constructors too
  (`using Base::Base;`), and a type that inherits constructors needs a default
  initializer on each data member; upstream inherits only its assignments. One of a nested type of a dependent base, `using B<T>::Inner;`,
  is `using typename B<T>::Inner;`, and one of a member template an alias
  template of it; upstream omits `typename` and emits `using B<T>::Inner;`
  for a member template, so neither compiles. A using-directive in a type, `using std::_;`, is
  `using-directive-in-type`; upstream emits `using namespace std;` in the
  class, which does not compile (`using_declaration_public`,
  `using_dependent_nested_type` and `using_std_in_type_error` ports).
- A converting constructor is `explicit` unless `this` is declared
  `implicit`, as types.md says `implicit` reverses the Cpp1 default
  (`explicit_constructors` port); a call without arguments is never
  `explicit`, to a default constructor `(out this)`, a constructor whose
  parameters have defaults or one of a pack (`zero_argument_constructor`
  port), so `{}` copy-list-initializes a value. Upstream marks
  `explicit` only a constructor with no parameter besides `this`, so its
  converting constructors convert implicitly and `return {};` from a Cpp1
  function does not compile. A list `return (a, b);` from `-> T` is
  `return T{a, b};`, where upstream writes `return { a, b };`, and an
  assignment sets a member or base from a list as `m = M{a, b}` or
  `B::operator=(B{a, b})`, and a member without a move assignment, as a
  `std::atomic`, as its value `m = M::value_type{a, b}`
  (`cpp2::impl::assigned_type<M>`), where upstream writes the comma operator
  `m = a, b` or `B::operator=(a, b)`. A member's declared initializer of
  one value `m: M = (x)` or `m: M = x` is assigned as `m = x` when `M` is
  assignable from `x`, else as `m = M{x}` (`cpp2::impl::assign_braced`), so a
  member `m: M = 2` of a type written in Cpp2 without a converting assignment is
  set, where upstream's `m = 2` does not compile. Elsewhere `v = (a, b)` and `v = ()`
  for `v: T` of a Cpp2 type assigned from itself, and to `this` in a member
  of one, are `v = T{a, b}` and `v = T{}`, where upstream writes
  `v = { a, b }` and `v = {}`, which a converting assignment such as
  `operator=: (inout this, n: int)` takes as `0` (`default_constructor_braces`,
  `assignment_member_list` and `assignment_empty_list` ports).
- A capture that a function expression only changes, `:(x) = total$ += x`, is
  `unread-capture`, since each change of the copy is lost; upstream accepts it,
  and `total` keeps its value (`unread_capture_error` port).
- A function expression with captures is `mutable` only when its body may
  change a capture (LANGUAGE.md, "Functions and parameters"), so one that
  only reads them can be called through an `in` parameter; upstream makes
  every capturing function expression `mutable`, which a call through a
  `const` reference rejects (`capture_reading_lambda` port).
- A function expression in a member function with `this`, directly or
  nested in others, captures `[this]` when its text names `this`, a
  non-static data member or a member function with `this` (in an
  interpolation too), or any name a base not declared here may declare, so
  it reads members and calls member functions by UFCS; a name in an
  unevaluated operand (`decltype`, `type_of`, `sizeof`, `alignof`,
  `noexcept`) does not count. One that names none captures nothing, which Clang's `-Wunused-lambda-capture` asks for. A local or parameter of the member function named
  without `$` is `uncaptured-name`, as in any other function, and a member
  named without `this.` or `$` is `unqualified-member`, since only a function
  expression that names `this` refers to the object
  (`unqualified_member_error` port).
  Upstream captures `[&]` in the outermost one, which captures such a name by
  reference, so a stored lambda then dangles, and nothing in nested ones
  (`nested_lambda_this` port). One in a data member's initializer has no
  `this`, so a non-static data member it names without `$` is
  `member-without-this`, suggesting the capture `n$`, and `this` there is
  `this-outside-member`, suggesting `this.n$`; upstream emits a lambda that
  does not capture `this`. One in a member function's default argument has
  no `this` either, so `this` there is `this-outside-member`; upstream emits
  a lambda with a capture-default, which Cpp1 rejects there
  (`nested_lambda_member` and `member_lambda_local_error` ports).
- The value after `is` is one prefix expression, as operands of the binary
  operators are, so `x is 1 && y is 2` is two tests; next to an operator
  other than `&&` and `||`, `x is 1 + 1`, a test without parentheses is
  `is-operand`. Upstream takes the rest of the
  expression, `x is (1 && (y is 2))` and `x is (1 + 1)` (`is_operand_precedence`
  and `is_operand_error` ports). `!o is void` is `is-operand` too, where
  upstream tests the `bool` `!o` (`is_negated_subject_error` port).
- A range's bounds are whole binary expressions, `n - 2 ..< n` being
  `(n - 2) ..< n`; upstream's first bound is one operand, `n - (2 ..< n)`,
  which does not compile (`range_first_bound` port). A signed and an unsigned
  bound, `lo ..< v.size()`, are `mixed-sign-comparison` unless the signed one
  is a literal that is not negative; upstream converts a negative one to a large
  value (`range_mixed_sign_error` port).
- A `forward` parameter with a deduced pointer type, `forward p: * _ is C`,
  is `forward-deduced-pointer`. Upstream emits `auto&& p`, which drops the
  pointer and checks `C` on the pointer type (`forward_pointer_parameter_error`
  port).
- A `move` parameter lowered to a forwarding reference (`x: _`, a typed pack
  or `x: T` with `T` the function's type parameter, also one a concept
  constrains, `<T: C>`) is constrained to
  rvalues. Upstream accepts an lvalue there, and the parameter's last use
  moves from the caller's object (`move_parameter_lvalue_error` port).
- A constrained `in`, `copy` or `inout` parameter `x: _ is C` lowers to
  `C auto const&`, `C auto` or `C auto&`, so overloads on
  `_ is std::integral` and `_ is std::signed_integral` are ordered by
  subsumption. Upstream emits `auto const& x` with a `requires` clause, and
  GCC reports the call as ambiguous. A `move` or `forward` parameter, and one
  with an operator constraint, take their type from an invented template
  parameter that the `requires` clause constrains, so `forward` overloads are
  ordered too (`constrained_parameter_overloads` port).
- In a range `for` with a `next` clause, `break` does not run `next` (#1436),
  and a labeled `continue`, in the loop's body or a nested loop, runs `next`,
  which upstream skips (`labeled_continue_runs_next` and `for_next_break`
  ports).
- A deduced `move` statement or loop parameter takes only an rvalue
  (`move_statement_parameters` port), as a typed one and a `move` function
  parameter do. Upstream rejects `move` statement parameters, and binds a
  deduced `move` loop parameter to an lvalue element, whose last use moves
  from the range (`move_loop_parameter_error` port).
- A typed `forward` statement or loop parameter binds an lvalue or an rvalue
  convertible to its type (`forward_statement_parameters` port), as a
  `forward` function parameter does. Upstream rejects `forward` statement
  parameters and drops a `forward` loop parameter's type
  (`forward_statement_parameter` and `forward_loop_parameter_type_error` ports).
- A range `for`'s `next` clause is outside the loop parameter's scope, so in
  `for v next i++ do (copy i)` it increments the enclosing `i`
  (`loop_next_scope` port); upstream emits it in the parameter's scope, where
  it names the parameter (`loop_next_enclosing_name` port).
- `(x)` in expression position is grouping everywhere, including a `for`
  range, so `for (v) do` iterates over `v`; a list needs two or more elements,
  or is a pack expansion, so `for (xs...) do` iterates the pack, also an
  empty one, which upstream's `{ xs... }` cannot deduce, and
  `for ((1, 2)) do` iterates the list `(1, 2)`.
  Upstream lowers any parenthesized range to a braced list, so `for (v) do`
  runs once over `{ v }`. A list range's elements are const, so an `inout`
  or `move` loop parameter over one is `list-range-passing`; upstream emits
  `auto&` and `auto&&`, which does not compile and copies
  (`parenthesized_range`, `pack_range` and `list_range_inout_error` ports).
- Cpp2 has no comma operator, so a parenthesized list inside a list is a
  nested initializer: `m: std::map<std::string, int> = (("CPU", 10), ("GPU", 15))`
  lowers to `{{"CPU", 10}, {"GPU", 15}}` (#1037), and an `@struct`'s list
  `r: rec = (mk(), (1, 2))` to `{mk(), {1, 2}}`. Upstream emits the comma
  operator (`nested_list_initializer` port).
- An assignment, written or generated from an `out this` constructor,
  sets a member that a leading statement sets as `m = (x)` as its one-value
  default `m: M = (x)` is set, `m = x` when assignable, else `m = M{x}`
  (`cpp2::impl::assign_braced`), so it converts as the constructor's
  `m(cpp2::impl::braced<M>(x))` does; upstream writes `m = x`, and its
  constructor `m{x}`. Clang warns `-Wbraced-scalar-init` for a fundamental
  member, which is assigned `m = {x}`. A base set as `B = (x)`, or by its
  declared initializer `this: B = (x)`, is assigned
  `B::operator=(cpp2::impl::assign_operand<B>(x))`, `x` when `B` is
  assignable from it, else `B{x}`, so a polymorphic base, which has no
  converting assignment, is set through its explicit constructor
  (`base_assigned_one_value` port), and an abstract one, which `B{x}` cannot
  construct, is a static assertion that suggests `B = _;`; upstream writes
  `B::operator=(x)`. A base set as
  `B = that` or `B = (that)` is copied or moved from
  `static_cast<B const&>(that)` or `static_cast<B&&>(that)`, at the last
  use of `that`, in a constructor and an assignment, so a
  `std::vector<std::any>` base is not given `that` as its one element,
  where upstream's `B{that}` recurses, and the move functions generated
  from copy functions that write it move the base, as upstream's do
  (`base_from_that` port).
- A type of qualifiers alone omits the `_` wildcard, so `p: * = x&;` is
  `p: *_ = x&;` and `(copy x: const)` is `auto const x`, as upstream's
  objects. In a parameter upstream drops the qualifiers: `(copy x: const)` is
  `auto x` and `(y: *)` is `auto const& y` (`const_wildcard_parameter_error` and
  `pointer_wildcard_parameter_error` ports).

## Metafunctions

- `@adt` declares a sum type whose cases have fields
  ([language/adt.md](language/adt.md)), and `@sealed` closes a polymorphic
  hierarchy, so an `inspect` that names every derived type needs no `is _`
  ([language/sealed.md](language/sealed.md)). Upstream has neither
  (`adt_metafunction` and `sealed_metafunction` ports).
- An argument a metafunction does not read is `metafunction-argument`, as
  the `T` of `@value<T> type` written for `@value <T> type`, or `@enum<u8,
  i32>`'s `i32`, and `@struct` takes only `noforward`; upstream ignores it
  (`metafunction_argument_ignored_error` port).
- A metafunction written twice on one type with the same arguments is
  `metafunction-repeated`; upstream applies it twice, which for most, such as
  `@hashable` and `@copyable`, redefines what it generates
  (`metafunction_applied_twice_error` port).
- A metafunction whose check rejects a member that an earlier metafunction
  generated says the two cannot be combined (`metafunction-combination`);
  upstream reports the member as if it were written, as for `@value @singleton`
  and `@enum @polymorphic_base`, emits Cpp1 that does not compile, as for
  `@hashable @enum`, or accepts the combination, as `@singleton @value`, whose
  singleton can then be copied. `@polymorphic_base` or `@interface` after
  `@struct` or `@cpp1_rule_of_zero`, whose type stays copyable, is rejected;
  upstream accepts both. `@noncopyable` deletes the copy functions, so it cannot follow
  `@struct`, `@enum`, `@flag_enum` or `@cpp1_rule_of_zero`, and they and the
  metafunctions that generate copy members, such as `@value`, `@copyable`,
  `@union` and `@interface`, cannot follow it; upstream accepts each, and the
  type is copied (`singleton_value_error` and `struct_noncopyable_error` ports).
- An untyped or `const` `@union` alternative is `union-alternative-type`;
  upstream fails to parse its own generated code
  (`union_const_alternative_error` port).
- A written `operator<=>` with a body in an `@ordered` type, or one of its
  variants or `@value` forms, gets
  `operator==: (this, that) -> bool = (this <=> that) == 0;` unless an
  `operator==` from `that` is written, so `==` and `!=` work, as
  metafunctions.md says every comparison does. Upstream generates none, and
  Cpp1 derives no `==` from a `<=>` that is not defaulted
  (`ordered_written_spaceship_equality` port).
- An `@ordered` type, or one of its variants or `@value` forms, that writes
  an `operator<=>` only from another type also gets the defaulted memberwise
  one from `that`, so its objects compare with each other, as
  metafunctions.md says. A parameter that names the type itself, qualified
  (`o: N::T`), through an alias (in a template, a member alias
  `Self: type == T<U>;` of its specialization) or `const`
  (`copy o: const T`), is from `that`, as it is for an `operator==` beside
  a memberwise `<=>` and for `operator-assignment-that`. In a template, one
  from a fixed specialization, `o: X<int>` in `X<T>`, is from another type,
  so `X<int>` declares two `operator<=>` from `X<int>`, which Cpp1 rejects
  as overloads that differ only in spelling; write it from `that`. Upstream generates none when any
  `operator<=>` is written (`ordered_spaceship_other_type` port).
- An `operator<=>` from `that` without a body gives a defaulted `operator==`
  also in a type that writes an `operator==` from another type, as types.md
  says it does. Upstream leaves it to Cpp1, which declares none then
  (`defaulted_spaceship_equality` port).
- A memberwise `operator==` or `operator<=>` (one without a body) takes its
  parameter as `const T&`, which Cpp1's defaulted comparison requires, so
  one whose parameter names the type, `o: X` in the template `X<T>`,
  compiles. Upstream writes `cpp2::impl::in<X>`, a dependent type that Cpp1
  rejects in a template (`template_memberwise_equality` port).
- The default constructor `@value` generates is not `explicit`, so an array of
  values can be list-initialized; upstream's is `explicit`. A written one is
  not either (see the converting constructors above) (`value_array_braces`
  port).
- An `@interface` may have a base, such as another `@interface`; upstream
  counts a base as a data object and rejects it ("interfaces may not contain
  data objects") (`interface_base` port).
- `@interface final type` and a `final this` function in an `@interface`
  are `interface-final`, since an interface exists to be derived from and
  overridden; upstream accepts both (`final_interface_error` port).
- `@basic_value` and the `@value` family reject a private default
  constructor (`value-non-public-special-member`, as a private or protected
  destructor), since metafunctions.md says they have public default
  construction; upstream accepts it (`value_private_default_constructor_error`
  port).
- `@hashable` also specializes `std::hash` for the type, calling its
  `hash()` through the runtime's `cpp2::member_hash`, so a `@hashable` type
  can be a member of another and a key of an unordered container; a type
  nested in a template gets no specialization. Upstream generates none, and
  its `hash()` of a member of a `@hashable` type does not compile
  (`hashable_unordered_key` and `hashable_member` ports).
- In a type that applies a metafunction, a data member, type or enumerator
  that shares a name a metafunction generates (`to_string`, `hash`, `is_A`,
  `as_A`, the type's own name, ...), or any member named like a generated
  `_` name, is `metafunction-reserved-name`; a written function may
  overload a generated function. Upstream reserves only `@enum`'s
  `operator=` and `operator<=>` and `@flag_enum`'s names, a function too,
  and lets the others reach Cpp1 (`hashable_reserved_name_error` port).
- `@struct`, `@basic_value` and the `@value` family reject an `override this`
  or `final this` function, which is virtual (metafunctions.md: "not
  polymorphic"); upstream rejects only `virtual this` (`struct_override_error`
  port).
- A member name that starts with `_` is reserved only when a metafunction
  generates it (`_value`, `_storage`, `_discriminator`); upstream rejects every
  such member name in a type that applies a metafunction
  (`metafunction_underscore_member` port).
- An `@enum` value may be written in decimal, hexadecimal, binary or octal,
  with digit separators and an integer suffix such as `u` or `ull`; upstream
  computes values only from plain decimal literals and takes any other as a
  non-numeric value, which must follow every default and decimal one
  (`enum_hexadecimal_value` and
  `enum_octal_value` ports).
- Each `@enum` value, written or implied, must fit the underlying type (or
  `i64` without one, `u64` for `@flag_enum`), so `@enum<u64>` holds the whole
  `u64` range. The range is known for a fixed-width type, `short`, `int`,
  `long long`, `signed char`, their unsigned forms and Cpp2's names for them
  (`ushort`, `uint`, `longlong`, `ulonglong`, `_schar`, `_uchar`); a value of
  another underlying type, as `long` or an alias, is not checked. Upstream truncates a value outside the underlying type, a
  negative one included (`300` and `-1` in `@enum<u8>` are 44 and 255), and
  rejects a negative value without one (`enum_value_out_of_range_error`,
  `enum_negative_value` and `enum_u64_value` ports).
- An `@enum` or `@flag_enum` value `as` an integer type other than `bool` is
  its value `as` that type, so `c as u8` and `c as int` of an `@enum<u8>`
  compile; upstream's `as` takes neither (`enum_as_integer` port).
- The underlying type of an `@enum` or `@flag_enum` is an integer type, or a
  name or `decltype` left to Cpp1; `@enum<double>`, `@enum<bool>` and
  `@enum<const int>` are `enum-underlying-type`, which upstream accepts,
  failing at a use, as is `@enum<5>`, which upstream generates into code that
  does not parse (`enum_floating_type_error` port).
- An `@enum` or `@flag_enum` type may have the name of a parameter or local
  of the functions it generates, such as `s`, `x` or `ret`; a generated
  parameter that would hide the type's name is renamed. Upstream rejects such
  a name ("use 's.' to refer to an object member")
  (`enum_generated_parameter_name` port).
- `@hashable` reads each data member as `this.m`, so a member named `ret`, as
  the generated hash's local is, is hashed; upstream hashes the local
  (`hashable_member_ret` port).
- A data member named `_` is copied, moved and hashed by generated members
  under its unique name; upstream's generated members name it `_`, which
  does not compile (`value_unnamed_member` port).
- A `@union` that is also `@hashable`, or `@ordered`, `@value` or one of
  their variants without an `operator<=>` from `that`, in either order, is
  `union-memberwise`, since its alternatives share storage; upstream emits
  Cpp1 that does not compile, for `@ordered` where two are compared, or fails
  to parse its own generated hash (`union_hashable_error` port).
- A partially ordered data member in an `@ordered`, `@weakly_ordered`
  or `@value` type without an `operator<=>` from `that`, of a floating-point
  type, a standard pair, tuple, optional, array, variant, sequence or ordered
  associative container, stack or queue holding one, an
  alias of one or alias template that names one with its arguments, or a type of this program, a type template's specialization and a type nested in one with their arguments included, whose `<=>` is partial or deleted by such a member,
  warns (`ordered-floating-member`) that the memberwise `<=>` is deleted, and
  names the `@partially_ordered` form; upstream emits it, which fails at
  the first comparison (`ordered_floating_member_error` port).
- `@union` move construction and assignment move the active alternative;
  upstream copies it (`union_move` port).
- Two `@union` alternatives with the same name are
  `union-duplicate-alternative`, at the second. Upstream reports a move
  twice from `that` in its generated move constructor, with no position
  (`union_duplicate_alternative_error` port).
- A `@union` declaring a default, copy or move constructor or assignment, or a
  destructor, which it generates, is `union-special-member`. Upstream
  generates its own as well, and the Cpp1 compiler reports the redefinition
  in generated code (`union_written_constructor_error` port).
- An `@enum` or `@flag_enum` named `type` is `enum-named-type`; upstream
  fails to parse its own generated enumerators. One with a base type is
  `enum-base`; upstream fails to parse its own generated code
  (`enum_type_name_error` port).
- A member with its type's name is `member-named-type`; upstream emits it,
  and the Cpp1 compiler reports a misplaced constructor or that the name is
  not a type (`member_type_name_error` port).
- A type and a function or object with one name in one scope, one of them
  declared by a using-declaration too, are `type-and-function`; upstream
  emits both, and the Cpp1 compiler reports a use of the type as "expected
  ';' before 'x'" or "'X' does not name a type". Declarations of different
  kinds in different branches of one `#if` group are accepted, the name's
  kind unknown; upstream defines an object outside the `#if`, so `#if X
  k: int = 1; #else k: type == int; #endif` does not compile when `X` is false
  (`type_function_same_name_error` and `conditional_kinds` ports).
- Two `@enum` or `@flag_enum` enumerators with the same name are
  `enum-duplicate-enumerator`, at the second. Upstream generates both, and
  the Cpp1 compiler reports the redeclaration in generated code. Two with
  the same numeric value, written or implied (`a := 1; b := 0; c;`), are
  `enum-duplicate-value`, as is a `@flag_enum` enumerator of value 0, the
  value of `none`; upstream accepts them, and `c.to_string()` is
  `"a"` (`enum_duplicate_enumerator_error` and
  `enum_implied_value_repeated_error` ports).
- A `@struct` with a base gets a memberwise constructor that sets the base from
  its initializer or by default; upstream emits an initializer `()` as
  `B{ () }`, which does not compile. A
  const member's parameter is not const, so the member may be const;
  upstream rejects the `forward` parameter it generates for one. It
  initializes the members with braces, and takes only arguments they
  brace-initialize from, so `s: S = (5)` for a `double` member is an error
  at the call rather than a narrowing in the constructor (`struct_base_default`
  and `struct_const_member` ports).
- `@regex` generates its matcher as Cpp1 with inline member definitions rather
  than as Cpp2 source, escapes quotes and control characters in string and
  character literals, and invalidates a capture group on a later failed match
  with a flag rather than upstream's `cpp2::regex::make_on_return` guard.
  The matcher's own names, other than the members the runtime calls, begin
  with `__cpp2_`, so a template parameter of the type or of a type enclosing
  it may be named `CharT`, `Iter`, `i` or `r`; upstream's matcher redeclares
  such a parameter. A template parameter with the name of a member the
  runtime calls, `context`, `entry`, `get_named_group_index`, `to_string` or
  `<name>_matcher`, is an error; upstream emits Cpp1 that does not compile
  (`regex_template_parameter_name` and `regex_escaped_quote` ports).
- A `@regex` member's raw string may have a delimiter, `R"d(...)d"`, so a
  pattern can hold `)"`; upstream reports an unknown string format
  (`regex_raw_string_delimiter` port).
- A `@regex` member's initializer may be adjacent string literals, joined
  after each is decoded, as in C++ (`"a" "b"` is `ab`). Upstream matches the
  text between the first and last quote, `a" "b`, and reports an unknown
  string format for a raw literal among them (`regex_adjacent_literals` port).
- A `@regex` pattern written as an ordinary string literal has its escape
  sequences decoded before it is parsed, so `"a\\d"` is the pattern `a\d`
  (a digit) and `"x\ty"` holds a tab, and an escape that a string literal
  cannot hold, such as `"a\d"`, is an error. Upstream parses the literal's
  text as written, so `"a\\d"` matches a backslash and a `d`. A pattern that
  holds a string interpolation, as `"^(ab)$"` or `$R"(^(ab)$)"`, is an error
  that suggests a raw string literal; upstream reports an unknown string
  format or a missing closing quote.
  A NUL or CR that a decoded pattern holds is a character of the pattern,
  which `to_string()` returns as one (`regex_literal_escapes` and
  `regex_literal_unknown_escape_error` ports).
- `@regex` diagnoses groups nested more than 256 levels deep, the limit on
  brackets in source; upstream overflows its stack.
- `@regex` diagnoses two members with one name; upstream diagnoses only two
  named `regex` and keeps the last of any others (`regex_duplicate_member_error`
  port).
- `@regex` diagnoses a `regex` or `regex_*` member declared with `==`, a
  compile-time constant that cannot hold a regular expression; upstream emits
  Cpp1 that does not compile (`regex_constant_error` port).
- `@regex` diagnoses patterns that upstream accepts and miscompiles: a group
  without its closing bracket, an initializer that is not a single string
  literal, a backslash before an unknown word character (`\Q`, `\R`, `\cK`), a
  reversed range, a character code above 255, a non-digit inside `\x{...}`
  or `\o{...}`, and, as in Perl, `\K` in a lookahead or lookbehind and a
  lookbehind that can match more than 255 characters (`(?<=a+)`, or one
  holding a backreference). An empty alternative, as in `|a` or `(|a)`, matches
  the empty string as in Perl, where upstream rejects one at the start of a
  group. A backslash before any non-word character quotes it, escapes
  inside a bracketed class are read as Perl reads them, `^` negates only first
  in a class, a `-` next to a class such as `\d` is literal, and `\x` without
  braces takes at most two hexadecimal digits, while blanks may surround the
  digits in braces (`\x{ 41 }`, `\o{ 101 }`). As in Perl, a `{` that does
  not start a quantifier `{n}`, `{n,}`, `{,m}` or `{n,m}` after an element is
  a literal character (`a{2B`, `x|{2}`), except right after a letter escape
  such as `\d`, where it is an error, and a bound with a leading zero, a
  `*`, `+` or `?` after `|` or `(?i)`, and a quantifier after a quantifier
  (`a**`, `a{2}{3}`; a lazy or possessive suffix such as `a*?` is not one) are
  errors. As in Perl, `\0` and a number of two or more digits that is not a
  group before it are an octal character of up to three digits (`\01`, `\12`,
  and `\18` is `\1` and `8`), where upstream rejects them as references or
  reads every digit of a longer number, a group may be referenced before it
  (`(?:\1b|(a))+`), which upstream rejects, a reference to a name that
  several groups have refers to the leftmost of them that is set, as perlre
  says, and so does `group("n")` (upstream refers to the first group of the
  name, so `(?:(?<n>a)|(?<n>b))\k<n>` does not match `bb` and
  `(?<n>a)|(?<n>b)` on `b` gives `group("n")` `""`), `group`, `group_start`
  and `group_end` with a name that no group has are a contract violation "no
  group named 'zz'" (upstream reads index -1), and `\g0` is an error.
  As in Perl, a group number with a leading 0 (`\g01`), `\k` with a number
  (`\k<1>`), blanks around a reference's name outside braces (`\k< n >`), and
  the modifier sequences `(?--i)`, `(?i^)`, `(?^d)`, `(?aaa)` and `(?dd)` are
  errors; upstream accepts all but the last two, as it rejects every `a` and
  `d` modifier. So are `[=a=]` and `[.a.]` in a bracketed class, which Perl
  reserves, where upstream reads their characters as members of the class. With the
  `x` modifier, whitespace and comments at the start of a pattern are skipped,
  where upstream matches them (`/ a/x` does not match `a`), and so are those at
  the start of a group that sets `x` (`(?x: a)`), while a group that clears it
  matches them (upstream reads the first character with the modifiers outside
  the group). Whitespace is not skipped inside an escape, so `/\x 41/x` and
  `/\k <n>/x` are errors, where upstream reads `\x41` and `\k<n>`. As in Perl, an
  unmatched `)` is an error (upstream matches it as a character), a group
  name must be a word that does not start with a digit, and the character set
  modifiers `a`, `aa` and `d`, which match ASCII as the default rules do, and
  `p` are accepted, as upstream's docs/notes/regex_status.md lists them (upstream rejects
  them); `u` and `l`, Unicode and locale rules, are errors. Only a
  pattern's first parse error is reported (`regex_unmatched_parenthesis_error`,
  `regex_repeated_group_name`, `regex_x_leading_space`, `regex_octal_escape` and
  `regex_empty_alternative` ports).
- In a `@regex` bracketed class, `\v` and `\V` match vertical whitespace,
  where upstream emits Cpp1 that does not compile, and the POSIX classes are
  Perl's: `[:digit:]` and negated ones such as `[:^alpha:]`, which upstream
  rejects. With `i`, `[:^upper:]` and `[:^lower:]` match no letter, as in Perl
  (`regex_class_vertical_space` and `regex_negated_posix_class` ports).
- With `i`, `@regex` matches a letter after an escape such as `\n` in either
  case (`/\na/i` matches `\nA`); upstream matches it in its own case only
  (`regex_case_after_escape` port).
- A `@regex` range after a comment that follows no element, as in `x|(?#c){2}`, is
  literal text, as in Perl; upstream repeats the empty comment
  (`regex_range_after_comment` port).
- `@regex` objects' `search(str, start)`, `match(str, start)` and
  `find_all(f, str, start)`, also with a length, search `str` from `start` as
  Perl does from pos(): `\G` matches at `start`, `^`, `\A`, `\b` and
  lookbehind see the text before it, and group positions count from the start
  of `str`; `find_all` starts each search, and `\G`, where the previous match
  ended. Upstream treats `start` as the start of the string
  (`regex_search_start_anchor` and `regex_search_start_position` ports).
- A `@regex` quantifier on an element of a fixed width that cannot backtrack
  or set a group (a character, a class, `.`, a sequence of them, or
  alternatives of one width) repeats in a loop, so `a*b` matches a string of
  a million characters; upstream recurses once per repetition and exhausts the
  stack. A repeated capturing group or element of variable width still
  recurses once per repetition (`regex_long_repetition` port).
- A `@regex` search or match first looks for the characters that every match
  holds, as Perl does: the longest literal of the pattern outside
  alternatives, lookarounds, letters under `i` and quantifiers that allow
  zero repetitions. When the text from the start position lacks them, it fails at
  once, so `(a*)*b` on a string of `a`s and `.*x` on one without an `x` end
  at once (`regex_required_literal` port); upstream tries every position and
  backtracks exponentially or quadratically. A pattern that has no such
  literal, as `^(\w+\s?)*$`, still backtracks as upstream's does
  (`regex_nested_repetition` port).
- A `@regex` repetition stops after an iteration that matches the empty string, as
  perlre says, so a lazy repetition of an element that may match nothing ends:
  `(?:a?)+?$` finds the empty match at the end of `b`
  (`regex_lazy_empty_repetition` port); upstream repeats the empty iteration
  without end (`regex_lazy_empty_iteration` port).
- A lazy repetition inside a repeated `@regex` group, as `^(?:a+?)+c`, matches
  `ac` and `aac`, as in Perl (`regex_lazy_in_repetition` port); upstream finds
  no match.
- A `@regex` object's `match` backtracks until a match ends at the end of the
  string, as metafunctions.md says ("match the entire string"), so `a|ab`
  matches `ab` and `a+?` matches `aaa`; upstream takes the first match and
  fails when it ends earlier. `find_all` continues after an empty match, as
  Perl's //g, where upstream stops at the first one, it calls a function
  expression that changes a capture, which upstream's `const&` parameter
  cannot call, and a `start` may be a
  signed integer, which upstream's `search` and `match` reject, and its
  `find_all(f, str, start)` compiles for no `start`.
  `start` and `start + length` are clamped to the string, and a negative
  `length` is an empty range, also where the sum would overflow, so the
  largest `int` as `length` searches to the end; upstream reads before the
  string for a negative `start`, searches past the range for a negative
  `length`, and overflows `start + length`, so such a search does not end
  (`regex_match_backtracks`, `regex_find_all_empty_match` and
  `regex_find_all_mutable` ports).
- `@regex` matches as Perl's documented rules (perlre) say. Where Perl's
  result depends on its optimizer, it deliberately differs: a group in a loop
  keeps the match of the last repetition that set it, as in PCRE and Python,
  where Perl sometimes leaves it unset (`(?:(a)|b)+` on `ab` leaves Perl's `$1`
  undefined, `(?:x(a)|b)+` on `xab` keeps it). Perl results that perlre does
  not state are not followed either: `(?|(a)|(b)(c))\2` matches `bcc` (Perl
  fails), `(?=(c+)?)[A-C]` matches `A` and `(?=1{0,3})\w{2}` matches `xb` (Perl
  fails), a group inside a negative lookahead is unset after it, since the
  lookahead succeeds only when its pattern fails (Perl keeps the group from the
  failed attempt; PCRE and Python leave it unset), and a backreference inside
  the group it names matches that group's previous repetition, as in PCRE, so
  `^(\1??.{2}){2}$` does not match `accycb` (Perl matches, with `$1` = `cycb`)
  (`regex_group_last_repetition` port).
- `@autodiff` is experimental and incomplete, as upstream's is: what it
  does not differentiate is an `autodiff` error (`AD: ...`), as upstream
  reports it, and is not translated (LANGUAGE.md, Metafunctions).
- `@autodiff` reverse mode handles `if` (the primal pass records the branch
  taken and the backprop pass replays it) and member functions, and diagnoses `for` loops, member
  access such as `t.a`, `break`, `continue`, prefix operators and a `return`
  before the end of the function, and rejects `order=` greater than 1, whose
  derivatives upstream generates with mismatched Taylor orders. Upstream's
  other limitations and messages are kept (`autodiff_reverse_order_error` port).
- `@autodiff` generates correct code where upstream's is invalid or different:
  a literal has no backprop statement, a discarded value `_ = x` has no
  adjoint, a copy `r = x` propagates `x_b += r_b`, a call neither resets nor
  aliases the adjoints its caller accumulates (an assigned `copy` parameter's
  adjoint starts at zero, and a repeated argument is passed as a copy),
  an assignment that overwrites a value saves the old value for the backprop
  pass (a block saves only the variables declared before it that hold a value) and leaves the
  returned values, `inout` and `out` parameters and members with the values
  the function gives them, a forward derivative initializes an `out`
  parameter, and a local declared without a value, before its derivative, a
  call's `out` or `move` argument passes its derivative the same way, in forward mode a `return` before the end of the function returns
  and a `break` or `continue`, also one naming an outer loop, jumps (upstream drops both),
  and a generated temporary and its derivative have the types of their values, so an `int`
  subexpression is not narrowed to `double`.
  A loop's `next` expression with an active value, `next y = y * x`, is an
  alpha limitation, where upstream drops its derivative.
  An `@autodiff` type at file scope is differentiated as one in a namespace,
  with its data members and the file-scope functions it calls. A member
  function may read a data member declared after it, and a type in a
  reopened namespace may use what the namespace's other blocks declare,
  which upstream cannot find. A called function declared outside the types
  and namespaces that enclose the `@autodiff` type, as in a sibling
  namespace, is an alpha limitation, since its derivative would be
  generated in a namespace the metafunction does not modify. A local of an alias of a type's name,
  `point: type == point_t;`, is differentiated as one of that type, and one
  of a class template's specialization, such as `point_t<int>` or an alias
  of one, with a derivative template specialized with the same arguments,
  where upstream treats it as passive. So is a deduced local that constructs
  one, `p := point()`, a typed one that constructs its own type,
  `p: point = point()`, which upstream rejects, and a local of a qualified name such as `n::point`,
  also through a namespace alias, which is diagnosed when the type is
  outside the scopes that enclose the `@autodiff` type. A qualified alias
  names its type from its own scope, so a local of `n::real` for
  `real: type == double;` is active. A specialization of a Cpp1 template
  with an active Cpp2 type argument, such as `std::vector<point>`, is active,
  with the derivative type `std::vector<point_d>`, where upstream treats it
  as passive, and a member of a Cpp1 type, `p.first`, keeps its name in the
  derivative. An alias template's default arguments are used, so a local of
  `real<>` for `real: <T: type = double> type == T;` is active.
  A call by a qualified name, `n::f(x)` or `::f(x)`, calls the derivative of
  the function that scope declares, as an unqualified call does, and a
  qualified `==` constant, `n::k`, is passive, where upstream cannot find
  either. A `float` or `longdouble` is active, as a `double` is,
  with a derivative of the active type, where upstream treats a `float` as
  passive. A deduced local initialized with a floating-point value that
  depends on no active variable, such as `1e2` or `one()` for a declared
  `one: () -> double`, has a derivative, where upstream treats it as passive.
  A UFCS call `x.f(args)` of a function that `x`'s type does not
  have is differentiated as `f(x, args)`. The derivative type of a type that
  copies or moves, such as a `@value` or `@struct` type, copies or moves
  memberwise, so a copy `q := p` is differentiated, where upstream's
  derivative type cannot be copied. A call of a function that returns
  a type without a derivative, such as `int`, and changes no argument is
  passive, where upstream's derivative does not compile. A `==`
  constant is passive, and an `operator=` has no derivative, where upstream
  cannot find the constant and generates `operator=_d`. A passive
  expression has a zero derivative and a passive parenthesized
  operand keeps its parentheses, and a comparison or logical operation, such as
  `b := x > y`, is passive, where upstream generates `r_d = ;`, reports that
  relational expressions are not handled, or
  computes `x * (n + 1)` as `x * n + 1`.
  A local `==` constant is passive, where upstream cannot find it.
  A function whose body is an expression, `= x * x;`, is differentiated as
  `{ return x * x; }`.
  A named return's initializer, `-> (r: double = x * x)`, is differentiated
  as an assignment where the body begins, where upstream drops it.
  A passive argument of a called function's active parameter, such as `2`
  for a `double`, passes a copy with a zero derivative. A call that omits an
  argument with a default passes the default, as the derivative's parameters
  have none, where upstream's call omits it and does not compile.
  A call of a function the program declares with the name of a special
  function, such as `sin`, is differentiated as that function.
  A function with an unnamed return cannot declare `r`, the name of its
  differentiated return value, nor a name a derivative gives another name's
  derivative, `x_d` beside `x`, where upstream's derivative redeclares it.
  An expression of an experiment, a for-comprehension or `?`, is an alpha
  limitation. An `assert` in the function is checked by
  its derivatives where the function checks it: in the forward derivative,
  and in the reverse derivative's primal pass, which a block's rerun in the
  backprop pass does not repeat (`autodiff_assertions` port); upstream drops
  it. So are the function's `pre` and `post` contracts, which the
  derivatives check on the primal values; upstream drops them.
  A compound assignment `a += b`, `-=`, `*=` or `/=` is differentiated as
  `a = a op (b)`, and `this.m` for a data member as `m`, where upstream
  takes the compound one as `a = b` and reports `this.m` as not found. An active value stored in a member of an
  object whose type is not declared in the file, `c.v = x * x` for a Cpp1
  `C`, is an alpha limitation, where upstream's derivative does not compile.
  A deduced copy `w := v` of a variable has `v`'s type, so its derivative
  does, and in reverse mode an active local of a type that is neither a
  floating-point type nor declared in the file, such as a
  `std::vector<double>`, is an alpha limitation, where upstream's
  derivative does not compile (`autodiff_early_return`,
  `autodiff_reverse_overwrite`, `autodiff_return_initializer`,
  `autodiff_compound_assignment` and `autodiff_passive_parentheses` ports).
- `@autodiff`'s `rws_suffix=` sets the reverse-mode suffix; upstream sets the
  forward one. Diagnostics inside a derivative point at the function it was
  generated from (`autodiff_rws_suffix` port).
- `@print` writes upstream's form, with the members the metafunctions of the
  type and of the types nested in it generate, but not those built with a body
  only in Cpp1, as `@enum`'s conversion to its underlying type, and a
  declaration the printer does not understand is printed as written. Interpolations are expanded as lowering
  reads them, so `('\\')$` prints `cpp2::to_string('\\')`.
- `@sample_traverser` does not print upstream's trace of the reflected
  statement and expression grammar; its effect on generated code is the same.

## Generated code and runtime

- A dereference `p*` of a class other than `std::unique_ptr`,
  `std::shared_ptr`, `std::optional` and `std::expected` that has a unary
  `*` and a test for `bool`, compares with its value-initialized state and
  is not an iterator, as an `observer_ptr`, is checked to test true;
  upstream checks raw pointers and those four only (`observer_null_dereference`
  port).
- In declarations, the Cpp2 fixed-width types lower to Cpp1 types: the
  fundamental type for `i8` to `i32` and `u8` to `u32` (`signed char` for
  `i8`), and `std::int64_t`/`std::uint64_t` for `i64`/`u64`, also in a type
  alias's value and a template argument of a declared type. Upstream writes
  `cpp2::i32` and so on. In expressions, `as` targets, typed temporaries and
  `requires` clauses included, both write the runtime alias, as in
  `cpp2::u8(123)` and `cpp2::impl::as_<cpp2::i8>(x)`.
- Statements that share a source line are emitted on separate lines, each
  with a `#line` directive to that line where the output would map elsewhere
  without it, so Cpp1 compiler errors and run-time check messages name the
  right line; upstream keeps the statements on one line. A loop's `next`
  clause, emitted after the body, gets a `#line` back to its own line, where
  upstream's maps to the loop's closing line. Each of a function's
  `pre` and `post` checks names the line of its `pre` or `post`, in a block or
  expression body, in a destructor and in a constructor's first member
  initializer; upstream's name the line of the first statement, or a
  later one when there are named return values or the body is on the
  header's line. A constructor's member initializers and an assignment's
  leading member assignments are each on the line of their `member = value;`
  statement, a base or member set from its declared initializer on that
  initializer's line, and the assignment's other members on the line before
  them, the header's for the first (`member_initializer_lines` port), and a
  named return value on the line of its name (`named_return_lines` port);
  upstream's follow the
  header. A violation of a contract whose condition spans lines, or
  begins on a later line, names the contract's first line: the check keeps
  the condition's lines and its report gets a `#line` back to the first
  (`contract_lines` port); upstream joins the lines of an `assert`. Statements
  and contracts a metafunction generates are each on the line of the type
  that applies it, so a check in an `@enum`'s `from_string` or a `@union`
  accessor names that line (`metafunction_lines` port), where upstream's
  name the caller's line or an unrelated one; those of a member generated from a written one,
  as the move constructor and the assignments from `(out this, that)`, keep
  the written lines. A generated member's declaration in the type body, such
  as a `@value`'s `operator<=>` or a deleted copy constructor, is also on the
  type's line, after a `#line` of its own, so a compiler note on it names the
  type; upstream's run on to the lines after the type's last member.
  Code that runs past the last line of its declaration, such as the `}` of a
  function whose statements lower to several lines or the members of a
  `@union`, is on that last line, with a `#line` for each such line; in
  upstream's it runs on to the lines of the next declaration, where a
  debugger and a compiler note place it.
  A `requires` clause on a later line than its declaration's head, in each
  declaration and definition that copies it (a type template's out-of-line
  members included), a base on a later line than its type's head, and a
  helper base's copy of its member's default are each on their own line, with
  a `#line` back to the head's line after them; upstream's follow the
  header's lines (`contract_line_numbers` port).
- UFCS details: outside function bodies, `x.f()` inside `decltype(...)` in a
  type, or in a value template argument in a template's signature, calls a
  UFCS function object (below), or, where none applies (`x.f<T>()`), is the
  member call, or the free call `f<T>(x)` when `x` is a literal or a name
  declared with a fundamental type, which has no members
  (`ufcs_in_types` port); upstream's UFCS lambdas make a template's
  declaration and definition differ. In a function body a type's calls are
  UFCS calls, as elsewhere in it. Calls to members generated by metafunctions, such as
  `@union` accessors, are emitted as member calls. A default argument that
  holds a UFCS call or a function expression is parenthesized, since GCC ends
  a member's default argument in a type body at a `, name =` in the lambda's
  template head (`ufcs_default_arguments` port); upstream's does not compile.
  UFCS calls outside function bodies, and in the bodies of function
  expressions there, call one namespace-scope function
  object per callee (`ufcs_function_objects` port), where upstream emits a
  lambda in each, so a class template's member with one in a default
  argument fails to mangle in GCC, and a function template with one in a
  parameter's type or `requires` clause is declared and defined as two
  templates, which make a call ambiguous.
  The first index of a subscript that is not checked (`-no-subscript-checks`,
  or several indexes) is parenthesized when it begins with a UFCS call or
  another lambda, since `[[` begins an attribute
  (`unchecked_subscript_calls` port); upstream's does not compile.
  A subscript whose index expands a pack, `x[xs...]`, which may be several
  indexes, is not checked (`subscript_multiple_index_calls` port), where
  upstream checks it as one index and its output does not compile
  (`ufcs_in_return_type`, `ufcs_member_default_argument` and `pack_subscript`
  ports).
- Unused-warning attributes: an object named `_` is `auto_<line>_<column>`
  in every scope, and `auto_<file>_<hash>_<line>_<column>` at namespace scope, with
  each character of its file's name other than a letter or digit as `_` and
  a hash of its path as given and its text
  (upstream numbers them `auto_1`, `auto_2`, ... in each file, so the unnamed
  objects of a header and of a file that includes it, or of two translation
  units, have one name; `header_anonymous_objects` port), and a local one is
  `[[maybe_unused]]`. A `that` parameter is always
  `[[maybe_unused]]`; upstream marks it only in a type with no data members. The `inspect` subject is
  `[[maybe_unused]]`. So the Cpp1 compiles without `-Wall -Wextra` warnings
  that upstream's has (`tools/strict-compile.sh`).
- The first assignment of a list to a deferred local or an uninitialized `out`
  parameter constructs through `construct_from`, from the prvalue the list
  produces, so a type with no copy or move constructor can be initialized from
  a list without narrowing. The first assignment of any value to one of
  arithmetic type constructs from `std::type_identity_t<T>{value}`, so a
  constant that fits, such as `sizeof...(xs)`, does not narrow; upstream's
  `construct` narrows it in a braced initializer inside the runtime, which
  Clang rejects (`deferred_constant_initialization` port).
- Generated code includes the headers in `runtime/`, which are upstream's
  `include/` headers with patches to `cpp2util.h`, among them: a bounds-checked
  subscript builds its message only on failure, so it works in a constant
  expression; a subscript is bounds-checked when the container has a size and
  is indexable by an integer, as P3081's `std::as_const(x)[2]`, so
  `std::bitset` and a class without iterators are checked too, where
  upstream's check needs random-access iterators (`sized_subscripts` port);
  a container with a `key_type`, such as `std::flat_map`, is indexed by key
  and not bounds-checked (`keyed_subscripts` port), nor is a class that
  `cpp2::no_subscript_check` marks; `unchecked_cast` falls back to `reinterpret_cast` when
  `static_cast` does not apply; `deferred_init` and `out` have
  `construct_from`; `finally_presuccess` is constexpr, so a `==`
  function's postconditions are checked in a constant evaluation; and
  `deferred_init` holds its object in a union, and `out` reads the count of
  uncaught exceptions only at run time, so a `==` function with a named
  return value, a local initialized later or an `out` argument is a constant
  expression (`constexpr-deferred` port); and `x as T` where `x` is a
  `std::variant`, `std::any` or `std::optional` of type `T` is `x`, where
  upstream's overloads are ambiguous, and `x is T` is statically true, where
  upstream's is false for an optional or any (`as_same_type` port); and
  `x as T` of such an `x` holding a `T` that `T{x}` would also construct, as
  `std::vector<std::any>{x}` does, is the `T` it holds, where upstream's
  overloads are ambiguous (`as_list_from_dynamic` port); and `v as Y` of a
  `std::variant` with no alternative `Y`, as `v as bool` or
  `v as std::any`, throws, and where `Y{v}` constructs, as for
  `std::any`, is a static assertion that suggests `(v as A) as Y`, as
  `v is Y` is statically false, where upstream's overloads are ambiguous
  (`as_construct_from_dynamic` port); and
  `o as D` of a `std::optional` whose value type is a base of `D` is a
  static assertion, as `o is D` is statically false, where upstream's
  `static_cast`s the value to a `D` it is not (`as_optional_derived` port); and
  `o is T` of a `std::optional` holding a value is whether `o as T` returns
  it, so `o is *B` is false for an optional of a `D`, where upstream's
  compares pointees and is true, and `o as *B` of an optional of a `*D`
  converts the pointer, where upstream's throws (`is_optional_holds` port); and
  `x as const T` of such an `x` is the `T` it holds, as `x as T` is, where
  upstream's does not compile for a `std::any` and always throws for a
  `std::variant` (`as_const_target` port), and `x is const T` is true where
  it returns it, where upstream's is false for a `std::variant`
  (`is_const_target` port); and `x is T` ignores the top-level
  cv-qualifiers of `T` and of the type of `x`, so `x is const int` is true
  for an `int x`, where upstream's is false, also for an alternative of a
  `std::variant<const int, double>`, which `v as int` returns, where
  upstream's does not compile (`is_type_cv` port); and `cpp2::to_string`, which converts an
  interpolation, converts a `bool` and a `std::vector<bool>` or `std::bitset`
  element alone as `true` or `false`, also with a format, a `std::atomic`
  as the value it holds, also with a format, so `(n:x)$` of a
  `std::atomic<int>` is hexadecimal and `(d)$` of a `std::atomic<double>`
  the shortest text, `0.5`, a `std::integral_constant` by its value, also with a format, a class
  with a member `to_string()` by it, and else by a free `to_string` that is
  no template and takes exactly its type, before `std::to_string` and
  `operator<<`, and else as `std::format` formats it, as a range, a `char8_t`, `char16_t`, `char32_t` or `wchar_t` as its
  character in UTF-8, and a `std::reference_wrapper` as the value it refers to,
  also with a format, and formats the text of a value that `std::format`
  cannot format,
  where upstream's prints a class with an explicit `operator bool` as `true`,
  a `char8_t`, `char16_t` or `char32_t` as a number (also for `x as
  std::string`, which converts as `cpp2::to_string` does, so a `char8_t` 65
  `as std::string` is `"A"` here and `"65"` upstream),
  and an `@enum` value, a `std::reference_wrapper<std::string>`, a class
  with a free `to_string` or a range such as a `std::vector<int>` as
  "(customize me - no cpp2::to_string overload exists for this type)", and
  does not compile
  `(x is int:d)$`, `(r:.2f)$` for a `std::reference_wrapper<double>`,
  `(b[0]:>6)$` for a `std::bitset` or `(o:>6)$` for a `std::optional`
  (`interpolation_conversions` and `interpolation_ranges` ports); that text, for a
  type with no conversion, comes with a deprecation warning where the value
  is converted, where upstream's is silent; and the value query `x is (v)` of a
  class with an `op_is` member, a function or a member template that takes
  `v`, is `x.op_is(v)`, where upstream's never calls it (`is_op_is` port);
  and the predicate query `x is (pred)` of a `std::optional` or
  `std::expected` tests the value it holds, false when it holds none, as for
  an alternative of a `std::variant`, unless `pred`'s parameter is the
  optional or expected type itself, where upstream's passes `x` to `pred`,
  so a predicate on the value is false (`is_predicate_optional` port), and
  of a `std::any`, a predicate that does not take the `std::any` tests a
  value of its parameter's type that it holds, where upstream's compares
  the `std::any` with the predicate and is false, and a named function
  taking the `std::any`, `std::optional` or `std::variant` itself is its
  predicate, where upstream's call is ambiguous (`is_predicate_any` port); and
  a value query outside a template whose value can never match, which no
  `op_is`, predicate call or `==` takes, as `s is (1)` for a class `s` or
  `a is ("hi")` for a `std::any`, is a `static_assert`, where upstream's is
  false;
  and `x as B` for a base `B`, or a derived class,
  of an rvalue `x`, as at a last use, is an rvalue reference, where
  upstream's does not compile (`as_class_rvalue` port); and the value query `x is (v)` of
  a `std::optional` or `std::expected` is `x == v`, so `o is (std::nullopt)`
  is true for an empty optional, where upstream's compares only a held value
  (`is_value_optional_expected` port), and so is that of a `std::variant`
  against a `v` of its own type, where upstream's compares the held
  alternative with `v` and is false (`is_value_variant` port); and an integer
  or character literal `as` a class type converts as an object of its type
  does, so `5 as S` compiles as `x as S` does (`as_literal_class` port); and
  `pb as *D` for a pointer to a polymorphic base of `D` is
  `dynamic_cast<D*>(pb)`, which upstream's runtime rejects as an unsafe
  pointer conversion (`as_pointer_downcast` port), and with `-fno-rtti` a
  downcast, `pa* as D` or `pa as *D`, is a static assertion that `as` cannot
  check it, where upstream's `pa* as D` does not compile, and so is a test
  `pa* is D` or `pa is *D`, which upstream's runtime reports as a violation
  when it runs; and `x is D` or `p is *D` for a class `D` derived from a
  class without a virtual function is a static assertion that `is` cannot
  test the downcast, as `x as D` does not compile, where upstream's is
  false also for a `D`; and `p is *const int` is true for a `*int`, and a pointer
  test that is static for the pointee, as `pd is *B` for a base `B`, is
  true also for a null pointer, where upstream's is false
  (`is_pointer_pointee` port); and `x as bool` of an integer other than
  `bool` is a static assertion that suggests `x != 0`, where upstream's
  checks an `i8` at run time and rejects a `u8` and an `i32` with other
  messages, and so is `p as bool` of a pointer, which suggests
  `p != nullptr`, where upstream's rejects it as narrowing; and `p as
  std::unique_ptr<T>` or `p as std::shared_ptr<T>` of a raw pointer is a
  static assertion that taking ownership is not a conversion, which suggests
  `std::unique_ptr<T>(p)`, where upstream's takes ownership of an object it
  may not own; and `as` of a named `==` constant of a fundamental type, or of
  a value template parameter, or of either in parentheses, `(1) as u8`, is
  checked at compile time as a literal is, and an integer constant converts to a floating-point type that holds it
  exactly, so `k as u8` for `k: i32 == 5` and `5 as double` compile, where
  upstream's rejects both (`as_constant` port); and `x as O` or `p as *O`
  for unrelated polymorphic classes is a `dynamic_cast`, where upstream's
  does not compile (`as_cross_cast` port); and `o as T` for a
  `std::optional` `o` and a `T` it cannot hold, as `o as bool`, is a
  static assertion that suggests `o.has_value()`, where upstream's
  constructs `T{o}` or throws, and so is `e as T` for a `std::expected`,
  where upstream's `e as bool` is `e.has_value()` also for a
  `std::expected<bool, E>`; and `e as T` for a `std::expected` keeps the
  value category of `e`, so `inout` and `move` arguments take it, `e as B`
  is the base `B` of its value, and `e is T` is whether `e as T` returns
  it, so `e is const int` is true for a `std::expected<int, E>` that holds
  a value, and `e is B` for one of a class derived from `B`, where
  upstream's `e as T` is the const value and its `e is T` is true only for
  the value type (`as_expected` port); and `start ..< 5` for an `i64 start`
  compiles, where upstream's `range` constructor delegates to itself
  (`range_bound_types` port); and `range`'s iterator gives
  `end - begin` as the size, so a container constructed from two of them
  works, and steps back on `it--`, where upstream's `end - begin` is the
  negated size and its `it--` steps forward (`range_iterator_arithmetic`
  port); and a range of arithmetic bounds whose last is before its first,
  `5 ..< 2`, is empty, and a floating-point one, `0.5 ..< 3.0` or
  `0.5 ..= 2.7`, ends at its last, also stepping back from its end, where
  upstream's never end (`range_reversed` and `range_floating_iterators`
  ports); and a const range of a type that is not integral, such as a
  floating-point type or an iterator, iterates, where upstream's const
  iterator does not compile; and a range of
  a type without a default constructor, such as a user iterator, compiles,
  where upstream's does not (`range_user_iterator` port); and
  `r.contains(x)` tests `x < last` of the half-open range, so a range of a
  forward iterator needs no `--`, where upstream's tests `x <= r.back()`,
  and compares integers by value, also of mixed signedness, where upstream's
  converts a negative one to unsigned, so `(-5 ..< 5).contains(u)` is false
  for a `u64 u` of 3 (`range_contains` port). See
  [runtime/README.md](../runtime/README.md) (`bitset_subscript_bounds`,
  `constexpr_named_return`, `interpolation_character_and_float`,
  `as_shared_pointer_error` and `reversed_range` ports).
- The runtime also carries additions and headers used only by experiments,
  listed in [runtime/README.md](../runtime/README.md). They do not change
  programs that enable no experiment.

## Command line and diagnostics

- Each translation is checked by Clang in process, with the typed checks,
  and its `.cpp` is written only when neither reports an error;
  `-translate-only` translates without Clang, as upstream does. `-c` and
  `-exe path` compile in process to object files or an executable, with
  `-g`, `-O<level>`, `-library-hardening` and `-std=`; upstream has none of
  these flags.
- Status lines, `file(line,col): error: message` and `-format-colon-errors`
  follow upstream, but the file is printed as given on the command line, where
  upstream strips its directory.
- `stdout` as the path of `-output`, `-source-map` or `-MF` is the stream,
  and two of them cannot both go there. When an output goes to stdout (one of
  those, or the input `stdin`), status lines and `@print` listings go to
  stderr, so stdout holds only that output; upstream writes them to stdout
  with the Cpp1.
- A lone `-` is `- - missing compiler flag name`; upstream prints its
  version and exits successfully.
- Upstream's `-debug`, `-_debug` and `-_gen_build` are unknown flags.
- Messages do not end with upstream's `(at 'token')`.
- `-I directory` (also `-Idirectory`) adds a directory that included `.h2`
  headers are searched in, and `-MF file` writes a Make dependency file
  that lists the `.h2` headers read; upstream has neither. `-MF` requires
  an output file, not stdout, as the rule's target.
- When a constructor's statement where a member's `member = ...` is expected
  sets an earlier member, `member-not-initialized` says that statement comes
  too late, since the members are set in declaration order.
- Every error is reported, where upstream reports some only once and stops at
  the first lex or parse error: the first syntax error of each statement, and
  no metafunction or flow-analysis diagnostic on a declaration that has one,
  since those see what recovery left, nor on any declaration once an error
  outside every declaration header, function and object may have dropped a
  declaration. After a brace without its match, only the unmatched braces
  and the first error are reported. Upstream reports an unmatched `#else` one
  line late.
- A Cpp2 `{` that no `}` closes is reported at the outermost one, as upstream
  does at the end of the file, also inside a `(` or `[` left open, as in
  `f: () -> int = g(:() = {` while the body is typed. When a line of a
  block is indented at or left of the line where the statement of its `{`
  begins (left of it for a namespace, whose members are often not
  indented), or the line of its `}` left of it, the message also names the
  first such block, the innermost on that line, as the one missing its `}`,
  unless that is the reported `{`. A line is indented where its text begins,
  or, when it begins in a block comment or a raw string, where the line of
  its beginning does.
- Upstream's summary lines, such as `null initialization detected` and
  `==> program violates lifetime safety guarantee`, are not printed.
- An input whose output path an earlier input already writes
  (`d1/x.cpp2 d2/x.cpp2`) is an error; upstream overwrites the file.
- A translation with errors removes its output file, source map and
  dependency file left by an earlier run, so a build cannot use those;
  upstream keeps its output after a parse error. A
  directory as input is `input is a directory`, where upstream reports an
  error reading its lines.
- `-pure-cpp2` rejects a `.h2` input, which upstream splits into `.h` and
  `.hpp` files.
- In a header, each function defined outside its class, other than `main`,
  and each namespace-scope object is `inline`, so two translation units may
  include the header; upstream defines them non-inline, so such a program
  does not link (`header_function_two_units` port).
- A member function of a type in an anonymous namespace that is defined
  outside its class is `inline`, so `-Wunused-function` does not report one
  the program does not call; upstream defines it non-inline.
- A `.h2` input is a header whatever its output is named, so `-o x.hpp`
  and `-o stdout` keep the guard and the inline definitions; upstream's
  header is an output whose name ends in `h`. A header without Cpp2 is
  enclosed in its guard too; upstream copies it with no guard. The guard comes from the
  input's file name, with each lowercase letter and digit in upper case and
  each other byte, and a leading digit, as `_` and two hexadecimal digits,
  then `_`, a hash of the input's path and text and `_CPP2`
  (`a-b.h2` is `A_2DB_2EH2_<hash>_CPP2`), so distinct names, and `a/x.h2`
  and `b/x.h2`, have distinct guards; upstream's, from the output name with
  `_` for each other character, is `A_B_H_CPP2` for both `a-b.h` and `a_b.h`,
  and for `a/x.h` and `b/x.h` is `X_H_CPP2`, and is no identifier for `3d.h`
  (`header_guard_names` port).
- A deferred local that is never initialized reports
  `local variable x is never initialized`, where upstream reports a use
  before initialization (#1288), and one initialized only on a path that
  leaves reports `must be initialized on every path`. A branch that leaves, by `return` or another jump,
  does not join the others, so a local initialized only on the branches
  that continue, or on none where every branch leaves, is accepted;
  upstream requires both branches or neither to initialize it. An `if` that
  initializes a local on one branch only is one error at the local's
  declaration, naming the `if`'s line; upstream adds a second at the `if`.
  Initialization messages name an `out`
  parameter `out parameter x` and a named return `named return value r`,
  where upstream says `local variable` for both (`branch_leaves_uninitialized`
  port).
- A mention of a local or parameter after an explicit `move x`, before it
  has a new value, is a warning: `use-after-move`, `use-after-maybe-move`
  or, on a loop's next iteration, `move-in-loop`
  ([language/use-after-move.md](language/use-after-move.md));
  `-no-use-after-move` turns it off. Upstream has no such warning
  (`use_after_move` port).
- The warning `member-copied-not-moved` names a read `p.m` of a `move`
  parameter `p` that copies because it is not `p`'s last use. Upstream has no
  such warning (`member_copied_not_moved` port).

## Mixed Cpp1/Cpp2 files

- The translator reads each `.h2` header that the file includes, found
  beside the file and then in the `-I` directories, and knows its
  declarations as the file's own: `h.hb::get()` of a header's type `hb`
  calls its member (`ufcs_qualified_header_type` port), a last use of a
  header's type is moved, one passed to a header function's `inout`
  parameter is `inout-last-use`, and an `inspect` of a header's `@adt`
  type needs no `is _`. A header that is not found is `include-not-found`,
  and one with errors `include-error`, unless its `#include` is in an `#if`
  group other than a whole-file include guard (`header_missing_error`,
  `header_graph` ports). A header read inside an include cycle from an
  `#include` that precedes a file's code, which uses a type, function or
  object that file declares, is `include-cycle`, where upstream's output fails to compile ("'expr' does
  not name a type", "'eval' was not declared in this scope"). Upstream reads only its input, so a header's
  declarations are unknown to it (`include_cycle_error` port).

- A namespace-scope object that a later Cpp1 line names is defined before
  that line, with the objects before it and the definitions they need, so
  `int h = g + 1;` reads `g`'s value. Upstream defines every object
  after the Cpp1 lines, so `h` reads `g` before its initialization
  (`cpp1_object_names_cpp2_object` port).

- A `using` line begins Cpp2 only at file scope outside Cpp1 braces, in the
  documented forms `using a::b;` and `using a::_;` on one line. Other forms
  (`using a = b;`, `using namespace n;`, `using enum E;`, `using a::b, c::d;`)
  are Cpp1. Upstream treats every `using` line as Cpp1 (`using_directive_line`
  port).
- Each branch of an `#if`/`#elif`/`#else` counts Cpp1 braces from the depth
  at the `#if`, and only the first branch's set the depth after the
  `#endif`, as if it were taken. Upstream counts every branch, and counts once when every
  branch, `#else` included, opens the same number (`conditional_brace_depth`
  port).
- Each piece of a Cpp2 declaration in an `#if`/`#ifdef`/`#ifndef`/`#elif`/`#else`
  branch or a `#pragma` push region, such as `#pragma GCC diagnostic push`, is
  emitted inside copies of the directives that enclose it, and a region that
  encloses all code, such as a `.h2` header's own guard, encloses the
  definitions too. Upstream keeps the directives only around the forward
  declarations, so `#if 1 f #else f #endif` defines `f` twice, a function in
  `#ifdef UNDEFINED` is still defined, and a `.h2` whose guard macro is
  already defined still defines its functions
  (`conditional_function_definitions` port).
- A line that declares a qualified name as Cpp2, `a::b: namespace = { }` or
  `a::f: () -> int = 6;`, is Cpp2 and diagnosed (`qualified-declaration-name`);
  upstream copies each as a Cpp1 line, which does not compile
  (`qualified_declaration_line_error` port).
- A line whose name is followed by a block comment and `:`, as
  `g /* c */ : () = ...`, begins a Cpp2 declaration; upstream reads it as
  Cpp1. So does a line that begins inside a block comment that a Cpp2 line
  or a line holding only comments opened, `/* a\n b */ f: () = ...`, where
  upstream reads a line that begins inside any block comment as Cpp1
  (`comment_before_declaration_colon` port).
- A line `enum : int { ... };` or `struct : B { } b;`, an unnamed enum or
  class with a base, and `module :private;` are Cpp1; upstream reads them as
  Cpp2 declarations and rejects them (`unnamed_enum_line` port).
- A line that begins with metafunctions before a Cpp2 declaration,
  `@value S: type = { }`, is Cpp2, where the misplaced metafunction is
  reported; upstream reads it as Cpp1, which does not compile
  (`leading_metafunction_line_error` port).
- A line whose name holds a non-ASCII character, `π: double = 3.14;`, begins
  a Cpp2 declaration, where the character is reported; upstream reads it as
  Cpp1, which does not compile.
- A leading UTF-8 byte order mark is skipped; upstream reads the file as Cpp1.
- A CR that no LF follows ends a line, as in Cpp1; upstream reads a file
  with CR line breaks as a single line, so one whose first line is Cpp1 is
  copied as one Cpp1 line.
- Each line break, CRLF included, is read as an LF, so a `@regex` raw string
  pattern that spans CRLF lines holds an LF, as a Cpp1 raw string does, and
  the output's lines end with LFs; upstream keeps the CR in the pattern.
- `#include "x.h2"` after a block comment, or followed by a comment, spaces
  or the carriage return of a CRLF line, includes `x.h`; upstream changes the
  line only when it ends with `.h2"` (`include_header_trailing_comment` port).
- `#include <x.h2>` is read, found only in the `-I` directories, and
  includes `x.h`, as `"x.h2"`, also with `-pure-cpp2`; upstream copies it
  unchanged and rejects it with `-pure-cpp2`.
- A backslash at the end of a directive, a Cpp1 line or a comment outside Cpp2
  splices the next line onto it, so that line keeps its category. Upstream
  splices only directives, so a declaration after a splice inside a Cpp1
  string becomes Cpp2 (`spliced_cpp1_string` port).
- A block comment that a directive or an import opens continues it to the
  line that closes the comment, which is copied with it, as in
  `#include <x> /* a` and ` b */` on the next line. Upstream emits the
  comment's later lines after its generated `#include "cpp2util.h"`, which
  the open comment then hides, so Cpp2 code does not compile
  (`comment_opened_by_include` port).
- A Cpp1 line ending in an attribute, a specifier or `extern "C"` before a
  Cpp2 declaration, `[[deprecated]]`, `alignas(8)` or `static` on the line above
  `f: () -> int = 1;`, is `cpp1-specifier`; upstream emits it before the next
  Cpp1 declaration, which it then applies to. So is one ending in a template
  header or a requires-clause, `template <typename T>`; upstream applies it to
  the Cpp2 forward declaration, and not to the definition
  (`attribute_line_before_function_error` and
  `template_line_before_function_error` ports).
- A Cpp2 declaration after a Cpp1 declaration on its line,
  `int b = 2; g: () -> int = 2;`, is `cpp2-after-cpp1`; upstream copies it
  as Cpp1 text (`declaration_after_cpp1_error` port).
- A function whose return type is deduced and that a later Cpp1 line, object
  type, data member or type alias names is defined where it appears when it
  names nothing declared after it, so `auto n = twice(4);` or a data member
  `m: int = twice(4);` after `twice: (x: int) -> _ = x * 2;` compiles;
  upstream defines it with the other functions, after them
  (`deduced_member_initializer` port).
- A Cpp2 declaration that names a macro is ordered as if it named the words
  of the macro's definition, so a constant that `#define TWICE_K (k * 2)`
  names is declared before a signature or initializer using `TWICE_K`;
  upstream emits the constant in source order, after that use
  (`macro_names_later_constant` port).
- A type, an alias, a concept, or a function's or object's declaration,
  that names what only a later `#define`, Cpp1 declaration or included
  `.h2` header declares follows that line, so `f: (t: thing)`, a data
  member `c: thing` or `P: type == thing;` before `struct thing { };`
  compiles; upstream emits them before the Cpp1 lines
  (`mixed_cpp1_later_declarations`, `mixed_alias_names_later_cpp1`,
  `header_later_alias` ports). A namespace alias, using-declaration or
  using-directive of a `std` name follows each `#include` written after it
  and before its first use, where a use in a function body counts where
  the body is emitted; upstream emits it before them
  (`mixed_std_alias_before_include`, `mixed_std_alias_body_use` ports)
  (`function_names_later_struct` port).
- A Cpp1 line that names a later Cpp2 type, function, object, constant or
  namespace alias follows its definition or declaration, as it needs, so
  `static_assert(sizeof(rect) == 8);` or a Cpp1 function holding a `rect`
  before `rect: type` compiles, and a Cpp1 global initialized from a later
  object reads it initialized; one that uses an operator on a Cpp2 or Cpp1
  type follows the later free operator functions of that type; upstream
  emits the Cpp1 lines before the type definitions and the declarations of
  functions that name Cpp2 types (`mixed_cpp1_names_later_cpp2` port).
  One that names a type and its constexpr or deduced member function or
  constant, `static_assert(A::s() == 101);`, or an object of the type and the
  member, `auto x = a.d();`, follows the member's definition, where
  upstream defines it after every Cpp1 line (`mixed_cpp1_names_member` and
  `mixed_cpp1_names_member_through_object` ports)
  (`cpp1_function_names_later_type` port).

## Experiments

cppfrontier has opt-in language experiments, all off by default, so the
default language above does not depend on them. Enable one with
`-experiment=name` (repeated for each), all with `-experiment=all`, and list
them with `-experiment=list`; unlike upstream's flags, this flag is matched in
full rather than by unique prefix. [EXPERIMENTS.md](EXPERIMENTS.md) describes each experiment.
`-checked-arithmetic` checks integer overflow at run time (LANGUAGE.md,
"Integer overflow").
