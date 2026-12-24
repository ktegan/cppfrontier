# Sum types and pattern matching

A sum type is a value that is one of several cases, each with its own data: a
shape is a circle or a rectangle, a result is a value or an error. In
cppfrontier you declare one in a few lines, take it apart by pattern, and the
compiler tells you when you forget a case.

## Example

```cpp
#include <format>
#include <iostream>
#include <string>
#include <vector>

Shape: @adt type = {
    Circle: (radius: double);
    Rect:   (width: double, height: double);
    Empty:  ();
}

describe: (s: Shape) -> std::string = inspect s -> std::string {
    is Shape::Circle(r) if r > 100.0 = "a huge circle";
    is Shape::Circle(r)              = std::format("a circle of radius {}", r);
    is Shape::Rect(w, h) if w == h   = "a square";
    is Shape::Rect                   = "a rectangle";
    is Shape::Empty                  = "nothing";
};

width: (s: Shape) -> double = {
    if s is Shape::Circle(r) { return 2.0 * r; }
    (w, _) := s as Shape::Rect else { return 0.0; }
    return w;
}

main: () = {
    shapes: std::vector<Shape> = (
        Shape::Circle(2.0), Shape::Rect(3.0, 3.0), Shape::Rect(3.0, 4.0), Shape::Empty()
    );
    for shapes do (s) {
        std::cout << describe(s) << ", width " << width(s) << "\n";
    }
}
```

```
a circle of radius 2, width 4
a square, width 3
a rectangle, width 3
nothing, width 0
```

What is new here compared with cppfront:

- **`@adt`** writes the case types, constructors, comparisons and accessors.
  Underneath it is a `std::variant`, so it costs the same.
- **Patterns** in `inspect` can name a case's fields (`Rect(w, h)`), skip one
  with `_`, add a condition (`if w == h`), and list alternatives (`is A | B`).
- **`if s is Circle(r)`** tests and names the fields in one step, and `r`
  exists only where the test held.
- **`(w, _) := s as Rect else { ... }`** does the same for the rest of the
  function, and the `else` must leave it.

The same patterns work on `std::variant`, `std::optional`, `std::any` and class
hierarchies.

## Forgetting a case

Add a case to a type and every `inspect` that does not handle it stops
compiling:

```cpp
Shape: @adt type = {
    Circle:   (radius: double);
    Rect:     (width: double, height: double);
    Triangle: (base: double, height: double);
}

area: (s: Shape) -> double = inspect s -> double {
    is Shape::Circle(r)  = 3.14159 * r * r;
    is Shape::Rect(w, h) = w * h;
};
```

```
7:30: error: inspect of 'Shape' does not cover Shape::Triangle - add alternatives or 'is _'
```

The same holds for an `@enum`, and for a class hierarchy whose base is marked
`@sealed`.

## Read more

- [`adt`](../language/adt.md) and [`sealed`](../language/sealed.md): the two
  ways to declare a closed set of cases.
- [`patterns`](../language/patterns.md),
  [`condition-bindings`](../language/condition-bindings.md),
  [`let-else`](../language/let-else.md) and
  [`destructuring`](../language/destructuring.md): each form in full.
