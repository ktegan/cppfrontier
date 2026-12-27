# Traits

*An experiment: enable it with `-experiment=trait`.*

A trait names a set of functions that a type can promise to have, and can
provide some of them itself. Traits here follow Rust's closely. They cover
three jobs that C++ spreads over base classes, concepts and CRTP: sharing
behavior between unrelated types, constraining a generic function, and
calling through one interface at run time.

## Example

```sh
cppfrontier -experiment=trait -exe demo demo.cpp2 && ./demo
```

```cpp
#include <format>
#include <iostream>
#include <string>
#include <vector>

Shape: @trait type = {
    area: (this) -> double;
    name: (this) -> std::string;
    describe: (this) -> std::string = std::format("{} of area {}", name(), area());
}

Square: @impl<Shape> @struct type = {
    side: double;
    area: (this) -> double = side * side;
    name: (this) -> std::string = "square";
}

// A type you did not write can implement your trait.
Shape_for_vector: @impl<Shape, std::vector<Square>> type = {
    area: (v: std::vector<Square>) -> double = {
        total: double = 0.0;
        for v do (s) { total += s.area(); }
        return total;
    }
    name: (v: std::vector<Square>) -> std::string = "group";
}

// Generic: one copy per type, no run-time cost.
print_larger: <T: Shape, U: Shape> (a: T, b: U) = {
    if a.area() > b.area() { std::cout << a.describe() << "\n"; }
    else { std::cout << b.describe() << "\n"; }
}

// Dynamic: one function, the type chosen at run time.
print_any: (s: dyn_Shape) = { std::cout << "any " << s.describe() << "\n"; }

main: () = {
    one: Square = (3.0);
    group: std::vector<Square> = (Square(2.0), Square(4.0));
    print_larger(one, group);
    print_any(one);
    print_any(move group);
}
```

```
group of area 20
any square of area 9
any group of area 20
```

`describe` is written once, in the trait, and every implementation gets it.
Neither `Square` nor `std::vector` has a base class or a vtable; `dyn_Shape`
is generated from the trait and used only where you ask for it.

## Errors where the mistake is

A generic function is checked against its traits where it is written, before
anyone calls it, and an implementation is checked where it is declared:

```cpp
#include <string>

Shape: @trait type = {
    area: (this) -> double;
    name: (this) -> std::string;
}

Square: @impl<Shape> @struct type = {
    side: double;
    area: (this) -> double = side * side;
}

twice: <T: Shape> (shape: T) -> double = shape.aera() * 2.0;
```

```
8:1: error: static assertion failed: 'Square' does not have the function 'name' of the trait 'Shape'
13:48: error: no 'aera' can be called as 'obj.aera(...)' or 'aera(obj, ...)', where the object is 'const Shape_archetype' and the arguments are none
```

(`Shape_archetype` is the stand-in for "any type with `Shape`" that the
function is checked with.)

## What else traits can do

- have associated types and constants, with defaults;
- have generic functions, such as `hash: <H: Hasher> (this, inout state: H);`;
- declare operators, so that `a + b` works for every type with the trait;
- require other traits, and take parameters of their own;
- be implemented for every type that has another trait.

## Read more

- [`trait`](../experiments/trait.md): every form with examples, a table that
  compares it with Rust, patterns, and how traits and CRTP work together.
