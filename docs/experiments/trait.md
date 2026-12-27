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

A trait may leave types to its implementations: with `Item: type;` in
`Iterator`, each implementation declares its own `Item`, and generic code over
`<I: Iterator>` names it `I::Item`.

A trait may have template parameters: `Into: @trait <T> type` is a trait for
each `T`, and a type may implement `Into<int>` and `Into<std::string>`.

A function of a trait need not take `this`: `Default` may declare
`make: () -> Self;`, where `Self` is the implementing type, and generic code
over `<T: Default>` calls `T::make()`.

An `@impl<Trait, Type>` may be a template, which implements the trait for many
types: `@impl<Show, std::vector<T>> <T: Show>` for each vector of values that
implement `Show`, `@impl<Print, T> <T: Show>` for each type that does.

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

A trait has an associated type for a type that each implementation chooses. A
bound, `Item: Show;`, is a trait or a Cpp1 concept that the type satisfies:

```cpp
Iterator: @trait type = {
    Item: type;
    next: (inout this) -> std::optional<Item>;
    collect: (inout this) -> std::vector<Item> = {
        result: std::vector<Item> = ();
        value := next();
        while value.has_value() next value = next() { result.push_back(value*); }
        return result;
    }
}
Count: @impl<Iterator> @basic_value type = {
    Item: type == int;
    i: int = 0;
    next: (inout this) -> std::optional<int> = {
        if i == 3 { return std::nullopt; }
        i++;
        return i;
    }
}
total: <I: Iterator> (copy it: I) -> I::Item requires std::integral<I::Item> = {
    result: I::Item = 0;
    value := it.next();
    while value.has_value() next value = it.next() { result += value*; }
    return result;
}
main: () = {
    c: dyn_Iterator<int> = Count();
    std::cout << total(Count()) << " " << c.collect().ssize() << "\n";
    _ = c;
}
```

```
6 3
```

A generic trait has an implementation for each list of arguments:

```cpp
Into: @trait <T> type = {
    into: (this) -> T;
    pair: (this) -> std::pair<T, T> = (into(), into());
}
Celsius: @impl<Into<double>> @struct type = {
    degrees: double = 0.0;
    into: (this) -> double = degrees;
}
Celsius_text: @impl<Into<std::string>, Celsius> type = {
    into: (c: Celsius) -> std::string = "(c.degrees)$ C";
}
Add: @trait <Rhs> type = { Output: type; add: (this, rhs: Rhs) -> Output; }
Add_int: @impl<Add<int>, int> type = {
    Output: type == int;
    add: (a: int, b: int) -> int = a + b;
}
label: <T: Into<std::string>> (x: T) -> std::string = "<" + x.into() + ">";
sum: <T: Add<T>> (a: T, b: T) -> T::Output = a.add(b);
main: () = {
    c := Celsius(21.5);
    std::cout << label(c) << " " << c.pair<double>().second << " " << sum(1, 2) << "\n";
}
```

```
<21.5 C> 21.5 3
```

A function without `this` constructs a value, or tells something of the type.
`Self` is the type that implements the trait:

```cpp
Default: @trait type = {
    make: () -> Self;
    several: (n: int) -> std::vector<Self> = {
        result: std::vector<Self> = ();
        for 0 ..< n do (_) { result.push_back(make()); }
        return result;
    }
}
From: @trait <T> type = { from: (x: T) -> Self; }
Meters: @impl<Default> @impl<From<int>> @struct type = {
    n: int = 0;
    make: () -> Meters = Meters(1);
    from: (x: int) -> Meters = Meters(x);
}
Default_int: @impl<Default, int> type = { make: () -> int = 42; }
second: <T: Default> () -> T = T::several(2)[1];
convert: <T, U: From<T>> (x: T) -> U = U::from(x);
main: () = {
    std::cout << second<Meters>().n << " " << second<int>() << " " << int::make() << " "
              << convert<int, Meters>(7).n << "\n";
}
```

```
1 42 42 7
```

A trait has an associated constant for a value that each implementation gives.
One with a default, an associated type with a default and a parameter with one,
which may be `Self`, can be left out:

```cpp
Shape: @trait type = {
    sides: const int;
    name: std::string_view == "shape";
    describe: (this) -> std::string = "(name)$ of (sides)$";
}
Square: @impl<Shape> type = { sides: int == 4; }
Hexagon: type = { }
Hexagon_shape: @impl<Shape, Hexagon> type = { sides: int == 6; name: std::string_view == "hexagon"; }
Corners: @struct <T: Shape> type = { of: std::array<int, T::sides> = (); }
Join: @trait <Rhs = Self> type = {
    Output: type == Self;
    join: (this, rhs: Rhs) -> Output;
}
Word: @impl<Join> @struct type = {
    text: std::string;
    join: (this, rhs: Word) -> Word = Word(text + rhs.text);
}
twice: <T: Join> (x: T) -> T::Output = x.join(x);
main: () = {
    held: Corners<Hexagon> = ();
    std::cout << Square().describe() << ", " << Hexagon().describe() << " " << held.of.size() << " "
              << twice(Word("ha")).text << "\n";
}
```

```
shape of 4, hexagon of 6 6 haha
```

An implementation that is a template covers each type that its second argument
matches and whose template arguments satisfy its constraints:

```cpp
Show: @trait type = { show: (this) -> std::string; }
Print: @trait type = { print: (this); }
Show_int: @impl<Show, int> type = { show: (x: int) -> std::string = "(x)$"; }
Show_vector: @impl<Show, std::vector<T>> <T: Show> type = {
    show: (v: std::vector<T>) -> std::string = {
        result: std::string = "[ ";
        for v do (x) { result += x.show() + " "; }
        return (move result) + "]";
    }
}
Print_shown: @impl<Print, T> <T: Show> type = {
    print: (x: T) = { std::cout << x.show() << "\n"; }
}
main: () = {
    3.print();
    rows: std::vector<std::vector<int>> = ();
    rows.push_back(:std::vector<int> = (1, 2));
    rows.print();
}
```

```
3
[ [ 1 2 ] ]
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
bad4.cpp2(3,5): error: static assertion failed: an implementation of 'Show' for 'int' must be declared in the namespace of the trait or of the type, and be the only one that matches the type
```

Rejected: two implementations that match a type, even where one is for that
type only.

```cpp
Show: @trait type = { show: (this) -> std::string; }
Show_number: @impl<Show, T> <T: std::integral> type = { show: (x: T) -> std::string = "(x)$"; }
Show_int: @impl<Show, int> type = { show: (x: int) -> std::string = "int (x)$"; }
```

```
bad5.cpp2(3,1): error: another implementation of 'Show' for 'int' is declared, and neither goes before the other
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

- An iterator trait with one required function, an associated type, provided
  consumers, and adapters that are iterators themselves, as Rust's `Iterator`:
  [`trait_pattern_iterator.cpp2`](../../tests/ports/experiments/trait_pattern_iterator.cpp2).
- A writer trait whose decorators wrap any writer, as `std::io::Write`:
  [`trait_pattern_writer.cpp2`](../../tests/ports/experiments/trait_pattern_writer.cpp2).
- A state machine whose states are types:
  [`trait_pattern_state.cpp2`](../../tests/ports/experiments/trait_pattern_state.cpp2).
- Animals that the trait constructs, as Rust's `Animal::new(name)`:
  [`trait_pattern_factory.cpp2`](../../tests/ports/experiments/trait_pattern_factory.cpp2).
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
| `fn default() -> Self;`, `T::default()`, `i32::default()` | `make: () -> Self;`, `T::make()`, `int::make()` |
| `Self` | `Self` in the trait; an implementation names its type |
| `T: Default + Show` | `<T: Default>` with `requires Show<T>` |
| provided function with a body | the same |
| `fn hash<H: Hasher>(&self, state: &mut H);` | `hash: <H: Hasher> (this, inout state: H);` |
| `trait Entity: Named` | `this: Named;` in the trait |
| `impl Shape for Circle { ... }` | `Circle: @impl<Shape> type = { ... }` |
| `impl Shape for f64 { ... }` | `Name: @impl<Shape, double> type = { ... }` |
| `impl<T: Show> Print for T { ... }` | `Name: @impl<Print, T> <T: Show> type = { ... }` |
| `impl<T: Show> Show for Vec<T> { ... }` | `Name: @impl<Show, std::vector<T>> <T: Show> type = { ... }` |
| `type Item;`, `type Item: Show;` in the trait | `Item: type;`, `Item: Show;` |
| `type Item = i32;` in the `impl` | `Item: type == int;` |
| `const SIDES: i32;`, `const SIDES: i32 = 3;` in the trait | `sides: const int;`, `sides: int == 3;` |
| `const SIDES: i32 = 4;` in the `impl`, `T::SIDES` | `sides: int == 4;`, `T::sides` |
| `trait Add<Rhs = Self>` | `Add: @trait <Rhs = Self> type` |
| `I::Item`, `<Words as Iterator>::Item` | `I::Item`, `Iterator_Item<Words>` |
| `trait Into<T> { ... }`, `impl Into<i32> for Celsius` | `Into: @trait <T> type`, `@impl<Into<int>, Celsius>` |
| `<T: Show>`, `where T: Show` on a trait | `Named: @trait <T: Show> type` |
| `trait Neg { fn neg(self) -> Self; }`, `-x` | `Neg: @trait type = { operator-: (this) -> Self; }`, `-x` |
| `T: Add<T, Output = T>` | `<T: Add<T>>` with `requires std::same_as<T::Output, T>` |
| `let s: String = c.into();`, `Into::<String>::into(&c)` | `c.into<std::string>()` |
| `I: Iterator<Item = i32>` | `<I: Iterator>` with `requires std::same_as<I::Item, int>` |
| `Box<dyn Iterator<Item = i32>>` | `dyn_Iterator<int>` |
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
  in an `@impl` for it from outside, unless a trait bounds the type of the
  object, as in Rust.
- An operator that a type has, its own or that of the language, is called
  instead of one in an `@impl` for it from outside, also where a trait bounds
  the type of the object.
- Two implementations that match one type are an error at that type, not at the
  second implementation, unless both are for the same type: nothing compares
  the types that two templates match.
- Any file can reopen the trait's namespace, so nothing checks that two
  translation units implement a trait for a type in the same way.
- A body is checked against its trait only as the template rule below says;
  Rust checks each.
- The associated types of a type's own implementations are its members, so an
  `Item` serves each trait with an associated type of that name. A type that
  needs another for another instance of a generic trait implements that one from
  outside.
- The type that the result of a call has to be does not choose the
  implementation: write `c.into<int>()`, and `T::make()` rather than
  `Default::default()`.
- `std::string::make()` calls a member of `std::string`, which the translator
  does not know: declare an alias, `Str: type == std::string;`, and call
  `Str::make()`.

- An associated type may have a default, `Item: type == int;`, which stable Rust
  does not have.

Not covered: calls of a trait's functions in constant expressions, for which a
trait has constants.

## Rules and diagnostics

### Accepted form

```
trait:
    identifier ':' '@trait' ( '<' template-parameters '>' )? 'type' '=' '{' trait-body '}'

trait-name:
    qualified-identifier ( '<' template-arguments '>' )?

trait-body:
    ( required-trait | associated-type | associated-constant | trait-function )*

required-trait:
    'this' ':' trait-name ';'

associated-type:
    identifier ':' ( 'type' ( '==' type-id )? | trait-name | concept-name ) ';'

associated-constant:
    identifier ':' ( 'const' type-id | type-id '==' expression ) ';'

trait-function:
    identifier ':' ( '<' template-parameters '>' )? '(' ( 'this' | 'inout this' | parameter )? ( ',' parameter )* ')' ( '->' 'forward'? type-id )? ( ';' | '=' body )

external-implementation:
    identifier ':' '@impl' '<' trait-name ',' type-id '>' ( '<' template-parameters '>' )? 'type' requires-clause? '=' '{' ( type | constant | function )* '}'
```

Each parameter other than `this` has a declared type, any passing style other
than `forward`, and no default argument. A function without `->` returns
`void`.

### Rules

- A `@trait` type is declared at namespace scope, and has only required traits, associated types, associated constants, and functions
  taking `this`, `inout this` or no `this`, without
  contracts. Functions of the same name all take `this` or none does.
- A trait function may be generic, `feed: <H: Hasher> (this, inout h: H);`. Its
  template parameters are types and values, as those of a trait but without a
  default or a requires clause. An implementation declares a function template
  that takes at least what each bound promises: it is checked with the archetype
  of each bound, and a parameter without a bound stands for a type without
  members. Where a parameter is a value, or bounded by a concept or a generic
  trait, only a call checks it. The function that a trait provides is no member of the types that
  leave it out: a call finds it as it finds one of an implementation from
  outside, and its body is checked where it is called.
- A trait function may be an operator, `operator+: (this, r: R) -> Output;`,
  which an expression calls: it takes `this` and as many operands as the
  operator has. It is not `operator=`, and has no `that`, for which it writes
  `other: Self`. The unary and the binary `-`, `+` and `*` are different
  functions.
- A type implements an operator by its own `operator+`, or by one in an
  `@impl<Trait, Type>`, which takes both operands. For fundamental types and
  pointers the operator is that of the language, and the implementation leaves
  it out. The operators `[]` and `()` of a type from outside are also its own,
  since only a member function can be one.
- `a + b` finds an operator of an `@impl<Trait, Type>` where the trait is in
  scope, as for `x.f()` below, and in the namespace of the trait or of the
  operands. An operator that the type has comes first, and the one of the
  implementation is then a warning, unless the implementation is a template.
- A type implements a trait when it has `@impl<Trait>`, a base that does, or
  an `@impl<Trait, Type>`. It then has each function of the trait: `x.f(args)`
  is valid and its result converts to the declared return type. For a `void`
  function, any result is discarded. For `-> forward T`, the result is an
  lvalue that binds to `T const&`, or to `T&` for `inout this` and without
  `this`.
- `Self` in a trait names the implementing type. No declaration in a trait has
  that name.
- `T::f(args)` calls the function `f`, without `this`, of the trait that bounds
  the template parameter or associated type `T`. Where `T` is a fundamental
  type, or a type or alias declared in Cpp2 that has no base and no member `f`,
  it calls that of a trait in scope. `T::f<int>(args)` names the arguments of a
  generic trait, which are otherwise found as for `x.f(args)` below. An object
  does not name the function: `x.f()` calls only a member.
- An implementation declares a type member, an alias or a nested type, for each
  associated type of the trait and of those the trait requires, which satisfies
  its bound. A trait has at most one associated type of a name, its own or that
  of a trait it requires.
- An associated type may have a default, which an implementation that does not
  declare the type has. The default is looked up in the trait's scope, and may
  name `Self` and the trait's parameters, but no associated type.
- An implementation declares each associated constant of the trait that has no
  default with `==` and a type that converts to that of the trait. `T::size` names it
  as `T::f` does a function without `this`, with the type that the trait
  declares, and it is a constant expression. A default is looked up in the
  trait's scope, where a plain name is another constant of the implementing
  type. A name is one constant, and no function of the trait has it.
- The traits that bound a template parameter `T` are its constraint and each
  `Trait<T>` that the requires clause of its declaration joins by `&&`; likewise
  `Trait<T::Item>` for an associated type. Of several that have a function `f`,
  a call uses the first. Of several instances of one generic trait,
  `<T: From<int>>` with `requires From<T, double>`, it uses the one for the types
  of its arguments, where each parameter of the trait is the type of a parameter
  of `f`.
- `I::Item` is the associated type `Item` where a trait that bounds the template
  parameter `I` has it, and `I::Item::Next` that of a trait that
  bounds `Item`. It needs no `type` before it. `Iterator_Item<T>` names it for
  any type `T` that implements `Iterator`, such as one with an implementation
  from outside, or an associated type in the trait's own signatures.
- The template parameters of a trait are types, `T` or `T: Bound`, and values,
  `N: int`. The bound is a trait, a concept declared in Cpp2 or one of the
  standard library; another name is the type of a value. Each argument of an
  implementation satisfies its bound. A parameter is not a pack. It may have a
  default, which may name `Self` and the parameters before it; `Add` is then
  `Add<Self>` as the constraint of a parameter, in `@impl<Add>` and in
  `this: Add;`. `dyn_Add` takes each argument.
- Each list of arguments makes a trait of its own: `Into<int>` and `Into<long>`
  are implemented, required and used as a constraint apart. The generated
  templates take the implementing type first and then the trait's arguments,
  `Into_implemented<T, int>` and `Add_Output<T, int>`; `dyn_Into<int>` and
  `Into_archetype<int>` take the arguments alone, `dyn_Add<int, double>` also
  the associated types.
- A call `x.f(args)` of a function of a generic trait uses the implementation
  for: the arguments written, `x.f<int>(args)`; else those of the constraint
  where a template parameter, `_ is Into<int>` or an associated type with a
  bound is the declared type of `x`; else the only one that the type of `x` has;
  else the one for the types of `args`, where each parameter of the trait is the
  type of a parameter of `f`.
- A type may implement one instance by its members and others from outside. The
  function of the implementation from outside is then used for its instance.
  `x.f()` calls the member.
- A template parameter's constraint may name the parameter itself or a later
  one, `<T: Add<T>>` or `<T: Add<U>, U>`. This holds for any concept, and needs
  no experiment.
- A provided body is looked up in the trait's scope. In it a plain `f()` and
  `this.f()` call the implementing type's functions.
- `@impl<Trait>` may be on a type template. A type implementing a trait also
  implements each trait it requires, with an `@impl` of its own for each.
- An `@impl<Trait, Type>` is at namespace scope, in the namespace of the trait
  or of the type. It has the
  trait's associated types, and functions, each taking the type first instead of `this`, `inout` for `inout this`;
  one that takes no `this` in the trait has the same parameters. It may be in a
  header or in the file that includes the trait's header. A type has at most
  one implementation of a trait, or of each instance of a generic one.
- An `@impl<Trait, Type>` that is a template implements the trait for the types
  that `Type` matches, with template arguments that satisfy its constraints and
  its requires clause. `Trait` or `Type` names each template parameter, other
  than as `T::Item`. One for each type `T` is in the namespace of the trait;
  another in that of the trait, or of a type or alias that the arguments of the
  trait or `Type` name. Where these are all declared in this translation unit or
  in `std`, a template elsewhere is an error at its declaration, else where it is
  used. Two
  that match a type are both an error for it; neither is preferred for being
  more specialized. Where a trait bounds each template parameter and there is
  no requires clause, the implementation is checked for the archetypes, as a
  function template is; else for the types it is used for.
- A call `x.f()` finds a function of a trait where the trait is in scope: name
  lookup at the call finds the trait, as in its own namespace or after
  `using io::Write;`, or the trait constrains a template parameter or an
  `x: _ is Trait` parameter there. Where a trait with the function `f`, with as
  many parameters, bounds the declared type of the object `x`, the call is of
  the trait's. Else a member `f` comes first, then the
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
  namespace. An associated type of an archetype is a type without members, or
  the archetype of the trait that bounds it. Nothing is instantiated for a trait
  with an associated type that a Cpp1 concept bounds, or with a constant, whose
  value a body may need. The bodies that a generic
  trait provides are checked likewise, with a type without members, or the
  archetype of the trait that bounds it, for each parameter, unless one is a
  value or bounded by a concept.
- A trait has a `dyn_Trait` unless one of its functions, or of those it requires,
  takes no `this` or is generic, one of these traits has a constant, or a declaration in one, other than in a
  body, names `Self`: such functions could not be called on the held value.
- `dyn_Trait` is a template for the associated types of the trait, those of the
  traits it requires first, and holds types with those associated types. It
  implements the trait and those it requires. It holds any type
  that satisfies the trait and is `std::copy_constructible`, since it copies by
  cloning; a move-only type is rejected at the conversion.
- The names `Trait_implemented`, `Trait_types`, `Trait_Item` for each associated
  type `Item`, `Trait_default_Item` where it has a default, `Trait_calls`, `Trait_defaults`, `Trait_functions`,
  `Trait_archetype`, `Trait_opaque` where a generic function has a parameter
  without a bound, and `dyn_Trait` belong to the trait in its scope, and those
  of a generic trait also `Trait_only`, `Trait_any` and `Trait_T` for a
  parameter `T` without a bound.

Diagnostics:

- `trait-scope`: the trait is not declared at namespace scope.
- `trait-template-parameter`: a template parameter of a trait is a pack, or has a constraint that uses `&` or `|` or names the parameter
  itself or a later one.
- `trait-member-kind`: a member that is not a function, an associated type, a
  constant with a type or a required trait, or an associated type that is a template or `final` or has
  metafunctions.
- `trait-requirement`: `this: Name;` where `Name` is not a trait, or requires
  this one, or `Item: Name;` where `Name` is neither a trait nor a concept, or
  either with the wrong number of arguments for the trait, or the default of an
  associated type names another.
- `trait-type-conflict`: a trait has two associated types of the same name.
- `trait-associated-type`: `I::Name` in a function template that is checked
  against the archetypes, where the trait that constrains `I` has no associated
  type `Name`.
- `trait-function-conflict`: two traits that a trait consists of have a
  function of the same name, or a trait has one that takes `this` and one that
  does not, or a constant and another member of a name.
- `trait-function-contract`: a trait function has a contract.
- `trait-function-this`: a function with another `this`, as `move this`.
- `trait-function-form`: a function template with a pack, a default, a requires
  clause or a constraint that uses `&` or `|` or names the parameter itself or a
  later one, an operator function that is a template, `operator=`, or an operator
  function without `this` or with a number of operands that no expression has.
- `trait-deduced-return`: a deduced or named return; return `void`, or
  declare `-> T` or `-> forward T`.
- `trait-generic-parameter`: a parameter without a declared type, a
  variadic one, or a `forward` one.
- `trait-default-argument`: a parameter with a default argument.
- `trait-generated-name`: another declaration in the trait's scope, also
  in another block of a reopened namespace, uses one of the generated names,
  or a declaration in the trait is named `Self`.
- `trait-not-dyn`: `dyn_Trait` for a trait that has none.
- `trait-as-type`: a trait used as the type of an object, parameter,
  return or type alias, or within one, as in `*Shape` or
  `std::vector<Shape>`. A constraint `_ is Shape` and a value `Shape<T>`
  are not types.
- `impl-arguments`: `@impl` without arguments or with more than two, or an
  `@impl<Trait, Type>` with another metafunction, or a trait with the wrong
  number of arguments.
- `impl-not-trait`: the first argument of `@impl` names a declaration of this
  translation unit that is not a trait. A name this translation unit does not
  declare is a Cpp1 concept; an included `.h2` header's trait is declared in it.
- `impl-template-type`: an `@impl<Trait, Type>` in a template, or a template
  checked against a Cpp1 concept.
- `impl-template-parameter`: a template parameter of an `@impl<Trait, Type>` that
  neither the trait's arguments nor the type tell.
- `impl-scope`: an `@impl<Trait, Type>` in a type, one for each type `T` in
  another namespace than the trait's, or a template in a namespace of neither the
  trait nor a type that its arguments name.
- `impl-repeated`: a second implementation of a trait, with the same arguments,
  for the same type, or one for a type that another one matches.
- `impl-operator`: an `@impl<Trait, Type>` declares an operator that only the
  type itself can have, `[]` or `()`, or one of the language.
- `impl-operator-unused` (a warning): an `@impl<Trait, Type>` that is not a
  template declares an operator that `Type` has, which expressions call instead.
- `impl-recursive`: implementations that need each other, as for each `T: Show`
  and, of `Show`, for each `T: Print`.
- `impl-function-conflict`: a type implements two traits with a function of the
  same name that at least one of them provides, and does not declare it.
- `impl-associated-type`: an implementation does not declare an associated type.
- `impl-member-kind`, `impl-this`: a member of an `@impl<Trait, Type>` that is
  neither a function nor an associated type or constant of the trait, or a constant
  declared without `==`, or a function that takes `this`.
- `impl-instance-parameter`: a function of an `@impl<Trait, Type>` without a
  first parameter of a written type.
- `static-assertion`: what the compiler checks, as that the type has each
  function and constant, that an associated type and an argument of the trait satisfy their bounds, that the first parameter of an external function has the type
  (also through an alias), that the implementation is in the right namespace,
  and that the type implements each required trait.

Full entry: [`docs/EXPERIMENTS.md`](../EXPERIMENTS.md#current-experiments).

Tests: the ports `trait*.cpp2` in
[`tests/ports/experiments`](../../tests/ports/experiments), and
[`experiment_trait_test.cpp`](../../tests/unit/experiment_trait_test.cpp).
