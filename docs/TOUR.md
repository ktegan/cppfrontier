# A tour in eleven small programs

Each program is complete: save it as `demo.cpp2` and run
`cppfrontier -exe demo demo.cpp2 && ./demo`. Below each is what the compiler
or the program prints. Errors start with the line and column.

New to Cpp2? A declaration is `name: type = value`, `:=` deduces the type, and
`x$` captures a copy of `x` or, in a string, prints it.

## 1. Pointers that go stale

`push_back` may move every element, so `first` may point at freed memory.

```cpp
main: () = {
    names: std::vector<std::string> = ("Ada", "Grace");
    first := names.front()&;
    names.push_back("Edsger");
    std::cout << first* << "\n";
}
```

```
5:18: error: first refers into names, which 'names.push_back("Edsger")' on line 4 may invalidate - take first again after the change, or copy what it refers to before it
```

C++ compilers accept the same program without a warning. The check is on by
default and needs no annotations. [More](highlights/memory-safety.md)

## 2. Lambdas that outlive what they captured

`name$` copies the view, not the text it looks at. That stays true after it has
travelled through a function and a `std::function`.

```cpp
make_greeter: (name: std::string_view) -> std::function<() -> void> =
    :() = std::cout << "Hello, (name$)$!\n";

main: () = {
    title: std::string = "Ada";
    greet := make_greeter(title);
    title = "Grace";
    greet();
}
```

```
8:5: error: greet refers into title, which 'title = "Grace"' on line 7 may invalidate - take greet again after the change, or copy what it refers to before it
```

Take `name: std::string` instead and the lambda owns its text.

## 3. Reading a value that is gone

```cpp
send: (move message: std::string) = { std::cout << "sent (message)$\n"; }

main: () = {
    text: std::string = "hi";
    send(move text);
    std::cout << "length was (text.size())$\n";
}
```

```
6:31: error: text was moved on line 5 and is used here
```

Assign `text` again and the error goes away, or write `send(copy text)` to keep it. [More](language/use-after-move.md)

## 4. Types with cases, taken apart by pattern

`@adt` writes the constructors, comparisons and storage. A pattern names a case's
fields and can add a condition.

```cpp
Shape: @adt type = {
    Circle: (radius: double);
    Rect:   (width: double, height: double);
}

describe: (s: Shape) -> std::string = inspect s -> std::string {
    is Shape::Circle(r) if r > 100.0 = "a huge circle";
    is Shape::Circle(r)              = "a circle of radius (r)$";
    is Shape::Rect(w, h) if w == h   = "a square";
    is Shape::Rect(w, h)             = "(w)$ by (h)$";
};

main: () = {
    for :std::vector<Shape> = (Shape::Circle(2.0), Shape::Rect(3.0, 3.0), Shape::Rect(3.0, 4.0)) do (s) {
        std::cout << describe(s) << "\n";
    }
}
```

```
a circle of radius 2
a square
3 by 4
```

[More](highlights/pattern-matching.md)

## 5. The case you forgot

```cpp
Light: @enum type = { red; amber; green; }

may_go: (light: Light) -> bool = inspect light -> bool {
    is (Light::red)   = false;
    is (Light::green) = true;
};

main: () = { std::cout << may_go(Light::amber) << "\n"; }
```

```
3:34: error: inspect of 'Light' does not cover Light::amber - add alternatives or 'is _'
```

Add a case to a type, and the compiler lists every `inspect` to update.

## 6. Calls that show what they change

A function says that it sets a parameter with `out`, and so does the call.

```cpp
load: (name: std::string, out size: int) -> bool = {
    size = name.ssize() as int;
    return size > 0;
}

main: () = {
    size: int;
    ok := load("data.txt", size);
    std::cout << ok << size << "\n";
}
```

```
8:28: error: 'size' is passed to the 'out' parameter 'size', which sets it - write 'out size'
```

Write `load("data.txt", out size)`, and a reader sees where `size` gets its value.

## 7. Arithmetic that tells you

`-checked-arithmetic` stops at an integer overflow instead of going on with a
wrong number.

```sh
cppfrontier -checked-arithmetic -exe demo demo.cpp2 && ./demo
```

```cpp
average: (total: i32, count: i32) -> i32 = total / count;

main: () = {
    big: i32 = 2'000'000'000;
    std::cout << average(big + big, 2) << "\n";
}
```

```
demo.cpp2(5) int main(): Arithmetic safety violation: integer addition overflow
```

[More](language/checked-arithmetic.md)

## 8. Traits, also for types you did not write

This and the next three are experiments: each is off until you name it. A trait
lists functions, and can provide some of them.

```sh
cppfrontier -experiment=trait -exe demo demo.cpp2 && ./demo
```

```cpp
Speak: @trait type = {
    name:  (this) -> std::string;
    greet: (this) -> std::string = "Hi, I'm (name())$";
}

Dog: @impl<Speak> @struct type = {
    name: (this) -> std::string = "Rex";
}

// int gets the trait too.
Speak_for_int: @impl<Speak, int> type = {
    name: (n: int) -> std::string = "number (n)$";
}

main: () = {
    rex: Dog = ();
    seven := 7;
    std::cout << rex.greet() << "\n" << seven.greet() << "\n";
}
```

```
Hi, I'm Rex
Hi, I'm number 7
```

Generic functions can ask for a trait, and `dyn_Speak` chooses the type at run
time. [More](highlights/traits.md)

## 9. Errors with `?`, cleanup with `defer`

`e?` unwraps a result or returns its error. `defer` runs when the block ends, on
every path.

```sh
cppfrontier -experiment=try-operator -experiment=defer -exe demo demo.cpp2 && ./demo
```

```cpp
half: (n: int) -> std::expected<int, std::string> = {
    if n % 2 != 0 { return std::unexpected("(n)$ is odd"); }
    return n / 2;
}

quarter: (n: int) -> std::expected<int, std::string> = {
    defer std::cout << "tried (n)$\n";
    return half(half(n)?)?;
}

main: () = {
    std::cout << quarter(12).value() << "\n";
    std::cout << quarter(6).error() << "\n";
}
```

```
tried 12
3
tried 6
3 is odd
```

More: [`?`](experiments/try-operator.md), [`defer`](experiments/defer.md)

## 10. Things you must not forget to finish

A `@linear` value has to be used up exactly once on every path.

```sh
cppfrontier -experiment=linear -exe demo demo.cpp2 && ./demo
```

```cpp
Transaction: @linear<"commit or roll back"> type = {
    commit:   (move this) = { std::cout << "commit\n"; }
    rollback: (move this) = { std::cout << "rollback\n"; }
}

transfer: (amount: int, balance: int) = {
    t: Transaction = ();
    if amount <= balance { (move t).commit(); }
}

main: () = { transfer(5, 3); }
```

```
7:5: error: Transaction t is not consumed on every path - commit or roll back
```

[More](experiments/linear.md)

## 11. Lazy loops as values

```sh
cppfrontier -experiment=comprehension -exe demo demo.cpp2 && ./demo
```

```cpp
main: () = {
    numbers: std::vector<int> = (1, 2, 3, 4, 5, 6);
    squares := for numbers do (n) if n % 2 == 0 yield n * n;
    for squares do (s) { std::cout << s << " "; }
    std::cout << "\n";
}
```

```
4 16 36 
```

[More](experiments/comprehension.md)

## Where next

- [Quick start](../README.md#quick-start), in the browser or on your machine.
- [Coming from cppfront](COMING_FROM_CPPFRONT.md): what to change in existing
  Cpp2 code.
- [The experiments](highlights/experiments.md), and how to add your own.
- [How it works](HOW_IT_WORKS.md).
