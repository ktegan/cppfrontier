# `trait`

Enable with `-experiment=trait`.
Explores: a new feature.

## What it enables

Two metafunctions, modeled on Rust's `trait` and `impl`. `@trait` declares a
named set of member functions, some of which it may provide itself. A type
implements a trait only by saying so, with `@impl`:

- `Circle: @impl<Shape> type` implements it with its own members. A function
  that the trait provides and `Circle` does not declare becomes a member of
  `Circle`.
- `Shape_for_double: @impl<Shape, double> type` implements it for a type from
  outside it, such as `double` or a library type. Its functions take the
  value as their first parameter.

A trait is not a type. It is used as:

- a constraint on a template parameter, `<T: Shape>`, which also checks the
  template's body against the trait at its definition;
- `dyn_Shape`, a generated value type that holds any copyable type that
  implements the trait and calls it through virtual dispatch;
- a source of functions: `x.describe()` calls a function of a trait that is in
  scope, also when `x` is an `int`.

## Why it is useful

- **Behavior is added sideways.** A trait with one required function can
  provide ten more, and each implementing type gets them without a base
  class, a template parameter for the derived type, or a cast.
- **Generic code is checked at its definition.** A Cpp1 concept checks only
  the uses of a template: a body that calls something the concept does not
  promise compiles until some caller instantiates it with a type that lacks
  it. A trait-constrained function is instantiated once with an archetype, a
  type that has the trait's functions and nothing else.
- **Types are not matched by accident.** Two types that happen to have a
  function `run` do not both implement `Job`, and a trait without functions
  is a marker that a type opts into.
- **Type erasure without boilerplate.** `dyn_Shape` replaces a hand-written
  interface, templated model, `unique_ptr` and clone function. It is a value
  type: copying it copies the held object.

The costs: each trait generates a concept and several helper types, and every
`dyn_` call is a virtual call, with a heap allocation per held value. A
function template is checked against the archetype only when every template
parameter is trait-constrained.

## Prior art

- **Rust traits** are the model: nominal implementation, provided functions,
  supertraits, implementations for types declared elsewhere, the orphan rule,
  calls that see only the traits in scope, bodies checked against their
  bounds, and `dyn Trait`. [Compared with Rust](#compared-with-rust) lists what
  differs.
- **Haskell type classes** and **Swift protocols** (with protocol extensions)
  have the same parts. **Scala 3's `given`** supplies an implementation from
  outside the type.
- **C++0x concepts** (removed from the C++11 draft in 2009) type-checked
  constrained template definitions against archetypes, and concept maps
  adapted existing types to a concept. C++20 concepts check only uses.
- **CRTP** is how Cpp1 adds functions to a type sideways; see
  [Traits and CRTP](#traits-and-crtp).

Traits are new to this project. Upstream Cpp2 has no equivalent
metafunction.

## Example

```cpp
#include <iostream>
#include <string>
#include <vector>

Shape: @trait type = {
    area: (this) -> double;
    name: (this) -> std::string;
    describe: (this) -> std::string = name() + " of area " + std::to_string(area());
}

Circle: @impl<Shape> @partially_ordered_value type = {
    r: double = 0;
    operator=: (out this, r_: double) = { r = r_; }
    area: (this) -> double = 3.0 * r * r;
    name: (this) -> std::string = "circle";
}

Unit: @impl<Shape> @value type = {
    area: (this) -> double = 1.0;
    name: (this) -> std::string = "unit";
    describe: (this) -> std::string = "the unit shape";
}

Shape_for_double: @impl<Shape, double> type = {
    area: (side: double) -> double = side * side;
    name: (side: double) -> std::string = "square";
}

report: <T: Shape> (x: T) = { std::cout << x.describe() << "\n"; }

main: () = {
    report(Circle(1.0));
    report(2.0);
    std::cout << Unit().describe() << "\n";
    shapes: std::vector<dyn_Shape> = (Circle(2.0), Unit(), 3.0);
    for shapes do (s) { report(s); }
}
```

Output:

```
circle of area 3.000000
square of area 4.000000
the unit shape
circle of area 12.000000
the unit shape
square of area 9.000000
```

A trait can require another, whose functions its bodies can call, and a trait
without functions is a marker:

```cpp
Named: @trait type = { name: (this) -> std::string; }
Marker: @trait type = { }
Entity: @trait type = {
    this: Named;
    id: (this) -> int;
    label: (this) -> std::string = name() + "#" + std::to_string(id());
}
User: @impl<Named> @impl<Entity> @impl<Marker> type = {
    name: (this) -> std::string = "user";
    id: (this) -> int = 3;
}
main: () = { u: User = (); std::cout << u.label() << "\n"; }
```

```
user#3
```

Rejected at the definition, with no caller: a body that uses more than its
trait.

```cpp
twice: <T: Shape> (x: T) -> double = x.area() + x.perimeter();
```

```
bad1.cpp2(2,51): error: no 'perimeter' can be called as 'obj.perimeter(...)' or 'perimeter(obj, ...)', where the object is 'const Shape_archetype' and the arguments are none
```

Rejected: an implementation without a required function, and a type that has
the functions but does not say that it implements the trait.

```cpp
Shape: @trait type = { area: (this) -> double; }
Blob: @impl<Shape> type = { }
Disk: type = { area: (this) -> double = 1.0; }
total: <T: Shape> (x: T) -> double = x.area();
main: () = { d: Disk = (); std::cout << total(d); }
```

```
bad2.cpp2(2,1): error: static assertion failed: 'Blob' does not have the function 'area' of the trait 'Shape'
bad2.cpp2(5,41): error: no 'total' accepts these arguments: 'Disk' does not satisfy 'Shape'
```

Rejected: an implementation in a namespace of neither the trait nor the type.

```cpp
lib: namespace = { Show: @trait type = { show: (this) -> std::string; } }
app: namespace = {
    Show_int: @impl<lib::Show, int> type = { show: (x: int) -> std::string = "int"; }
}
```

```
bad4.cpp2(3,5): error: static assertion failed: an implementation of 'Show' for 'int' must be declared in the namespace of the trait or of the type
```

Rejected: a trait used as a type.

```cpp
total: (s: Shape) -> double = s.area();
```

```
bad3.cpp2(2,12): error: 'Shape' is a trait, not a type; use 'dyn_Shape' for a value of any type satisfying it, or constrain a template parameter with it
```

## Patterns

Each is a port that runs:

- An iterator trait with one required function, provided consumers, and
  adapters that are iterators themselves, as Rust's `Iterator`:
  [`trait_pattern_iterator.cpp2`](../../tests/ports/experiments/trait_pattern_iterator.cpp2).
- A writer trait whose decorators wrap any writer, as `std::io::Write`:
  [`trait_pattern_writer.cpp2`](../../tests/ports/experiments/trait_pattern_writer.cpp2).
- A state machine whose states are types:
  [`trait_pattern_state.cpp2`](../../tests/ports/experiments/trait_pattern_state.cpp2).
- Plugins held as `dyn_` values:
  [`trait_pattern_plugins.cpp2`](../../tests/ports/experiments/trait_pattern_plugins.cpp2).

## Traits and CRTP

A trait covers what CRTP is mostly used for: a provided function calls the
implementing type's functions, with no base class, no cast, and a check that
the type has them. The two also combine
([`trait_crtp.cpp2`](../../tests/ports/experiments/trait_crtp.cpp2)):

- A CRTP base that implements a trait, `Sided: @impl<Shape> <Derived> type`,
  implements it for each class derived from it. The functions that the trait
  provides then call the base's functions, not those the derived class
  declares with the same names; a derived class that replaces one has its own
  `@impl`.
- A CRTP base can call, on the derived object, the functions that a trait
  provides to the derived class.

A type whose base has a function that the trait also provides declares the one
to use, unless the base implements the trait.

## Compared with Rust

| Rust | Here |
| --- | --- |
| `trait Shape { fn area(&self) -> f64; }` | `Shape: @trait type = { area: (this) -> double; }` |
| `&mut self` | `inout this` |
| provided function with a body | the same |
| `trait Entity: Named` | `this: Named;` in the trait |
| `impl Shape for Circle { ... }` | `Circle: @impl<Shape> type = { ... }` |
| `impl Shape for f64 { ... }` | `Name: @impl<Shape, double> type = { ... }` |
| orphan rule, by crate | the same, by namespace |
| `use io::Write;` | `using io::Write;` |
| `fn f<T: Shape>(x: T)`, `x: impl Shape` | `f: <T: Shape> (x: T)`, `x: _ is Shape` |
| `Box<dyn Shape>` | `dyn_Shape`, a value that copies what it holds |

Differences:

- A type's own implementation is its members, so `c.area()` needs no trait in
  scope, and one member serves each trait with a function of that name. Where
  two traits both provide `f` for a type, or one provides what the other
  requires, the type declares the `f` to use; Rust has the caller choose, with
  `Trait::f(&x)`.
- A member that a type has is called instead of the function of the same name
  in an `@impl` for it from outside, so a function that is not the one
  called is an error at the implementation.
- Any file can reopen the trait's namespace, so nothing checks that two
  translation units implement a trait for a type in the same way.
- A body is checked against its trait only as the template rule below says;
  Rust checks each.

Not covered: associated types and constants, functions without `this`, generic
traits and functions, operators, implementations for every type that satisfies
a bound (`impl<T: Show> Print for T`), and an `@impl<Trait, Type>` that is a
template.

## Rules and diagnostics

### Accepted form

```
trait-body:
    ( required-trait | trait-function )*

required-trait:
    'this' ':' trait-name ';'

trait-function:
    identifier ':' '(' ( 'this' | 'inout this' ) ( ',' parameter )* ')' ( '->' 'forward'? type-id )? ( ';' | '=' body )

external-implementation:
    identifier ':' '@impl' '<' trait-name ',' type-id '>' 'type' '=' '{' function* '}'
```

Each parameter after `this` has a declared type, any passing style other
than `forward`, and no default argument. A function without `->` returns
`void`.

### Rules

- A `@trait` type is declared at namespace scope, is not a template, and
  has only required traits and non-template functions taking `this` or
  `inout this`, other than operator functions, without contracts.
- A type implements a trait when it has `@impl<Trait>`, a base that does, or
  an `@impl<Trait, Type>`. It then has each function of the trait: `x.f(args)`
  is valid and its result converts to the declared return type. For a `void`
  function, any result is discarded. For `-> forward T`, the result is an
  lvalue that binds to `T const&`, or to `T&` for `inout this`.
- A provided body is looked up in the trait's scope. In it a plain `f()` and
  `this.f()` call the implementing type's functions.
- `@impl<Trait>` may be on a type template. A type implementing a trait also
  implements each trait it requires, with an `@impl` of its own for each.
- An `@impl<Trait, Type>` is at namespace scope, in the namespace of the trait
  or of the type, and is not a template. It has functions only, each taking
  the type first instead of `this`, `inout` for `inout this`. It may be in a
  header or in the file that includes the trait's header. A type has at most
  one implementation of a trait.
- A call `x.f()` finds a function of a trait where the trait is in scope: name
  lookup at the call finds the trait, as in its own namespace or after
  `using io::Write;`, or the trait constrains a template parameter or an
  `x: _ is Trait` parameter there. A member `f` comes first, then the
  trait's, then a free function. A plain call `f(x)` does not find it.
- The trait's concept may be checked wherever a type is complete, also in a
  signature, a data member or a namespace-scope object, as for `Box<Circle>`
  with `Box: <T: Shape> type`.
- The first argument of `@impl<Name>` may be a Cpp1 concept, as
  `std::regular`, which is only checked. The type is then not a template.
- A namespace-scope function template whose template parameters are all
  trait-constrained, with no `requires` clause, no overloads and no
  deduced (`_`) or variadic parameters, is instantiated with the
  archetypes. Its overloads include those in another block of a reopened
  namespace.
- `dyn_Trait` implements the trait and those it requires. It holds any type
  that satisfies the trait and is `std::copy_constructible`, since it copies by
  cloning; a move-only type is rejected at the conversion.
- The names `Trait_types`, `Trait_calls`, `Trait_defaults`, `Trait_functions`,
  `Trait_archetype` and `dyn_Trait` belong to the trait in its scope.

Diagnostics:

- `trait-scope`: the trait is not declared at namespace scope.
- `trait-template`: the trait is a template.
- `trait-member-kind`: a member that is not a function or a required trait.
- `trait-requirement`: `this: Name;` where `Name` is not a trait, or requires
  this one.
- `trait-function-conflict`: two traits that a trait consists of have a
  function of the same name.
- `trait-function-contract`: a trait function has a contract.
- `trait-function-this`: a function without `this` or `inout this`.
- `trait-function-form`: a function template or an operator function,
  such as `operator=` or `operator+`.
- `trait-deduced-return`: a deduced or named return; return `void`, or
  declare `-> T` or `-> forward T`.
- `trait-generic-parameter`: a parameter without a declared type, a
  variadic one, or a `forward` one.
- `trait-default-argument`: a parameter with a default argument.
- `trait-generated-name`: another declaration in the trait's scope, also
  in another block of a reopened namespace, uses one of the generated names.
- `trait-as-type`: a trait used as the type of an object, parameter,
  return or type alias, or within one, as in `*Shape` or
  `std::vector<Shape>`. A constraint `_ is Shape` and a value `Shape<T>`
  are not types.
- `impl-arguments`: `@impl` without arguments or with more than two, or an
  `@impl<Trait, Type>` with another metafunction.
- `impl-not-trait`: the first argument of `@impl` names a declaration of this
  translation unit that is not a trait. A name this translation unit does not
  declare is a Cpp1 concept; an included `.h2` header's trait is declared in it.
- `impl-template-type`: an `@impl<Trait, Type>` that is a template or in one,
  or a template checked against a Cpp1 concept.
- `impl-scope`: an `@impl<Trait, Type>` in a type.
- `impl-repeated`: a second implementation of a trait for the same type.
- `impl-function-conflict`: a type implements two traits with a function of the
  same name that at least one of them provides, and does not declare it.
- `impl-member-kind`, `impl-this`: a member of an `@impl<Trait, Type>` that is
  not a function, or a function that takes `this`.
- `impl-instance-parameter`: a function of an `@impl<Trait, Type>` without a
  first parameter of a written type.
- `static-assertion`: what the compiler checks, as that the type has each
  function, that the first parameter of an external function has the type
  (also through an alias), that the implementation is in the right namespace,
  and that the type implements each required trait.

Full entry: [`docs/EXPERIMENTS.md`](../EXPERIMENTS.md#current-experiments).

Tests: the ports `trait*.cpp2` in
[`tests/ports/experiments`](../../tests/ports/experiments), and
[`experiment_trait_test.cpp`](../../tests/unit/experiment_trait_test.cpp).
