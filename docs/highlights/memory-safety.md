# Dangling references are compile errors

Cpp2 already checks subscripts, null pointers and initialization. cppfrontier
adds checks for the bug that is hardest to see in C++: using a pointer,
reference, `string_view` or iterator after the object it refers into has
changed or gone away. They are on by default and need no annotations in your
code.

## Example

```cpp
#include <iostream>
#include <string>
#include <string_view>
#include <vector>

first_word: (text: std::string) -> std::string_view = {
    view: std::string_view = text;
    return view.substr(0, text.find(' '));
}

main: () = {
    names: std::vector<std::string> = ("Ada", "Grace");
    first := names.front()&;
    names.push_back("Edsger");              // may move every element
    std::cout << first* << "\n";

    title: std::string = "hello world";
    word := first_word(title);
    title = "goodbye";                      // word refers into title
    std::cout << word << "\n";

    for names do (name) {
        if name == "Ada" { names.push_back("Alan"); }
    }
}
```

All three mistakes are reported, at the line that would go wrong:

```
15:18: error: first refers into names, which 'names.push_back("Edsger")' on line 14 may invalidate - take first again after the change, or copy what it refers to before it
20:18: error: word refers into title, which 'title = "goodbye"' on line 19 may invalidate - take word again after the change, or copy what it refers to before it
23:28: error: 'names.push_back("Alan")' may change names, the range of the enclosing for loop over names, which invalidates its iteration - change names after the loop, or loop over its indexes
```

cppfront accepts this program, and GCC compiles the result without a warning.

The check reads what each function does. It sees that `first_word` returns a
view into its argument, so it follows `word` back to `title`. It knows that
`names[1] = "Barbara"` changes one element and moves none, so `first` stays
valid across that line. It also follows calls into Cpp1 functions whose bodies
it can see, and knows the standard library's rules.

## Function expressions and threads

A function expression borrows what it captures, so it is followed like any
other borrow, through functions that return one, templates, `std::function`
and threads:

```cpp
#include <functional>
#include <iostream>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

greeter: (name: std::string_view) -> _ =
    :() = { std::cout << "hello " << name$ << "\n"; };

main: () = {
    hello := greeter(std::string("Ada"));   // the string ends here
    hello();

    threads: std::vector<std::jthread> = ();
    {
        text: std::string = "working";
        _ = threads.emplace_back(:() = { std::cout << text&$*; });
    }                                       // text ends, the thread may not have
}
```

```
12:22: error: this expression makes a temporary std::string, which this view or pointer would outlive - store it in a local first
17:9: error: threads, which runs until it is joined or ends, refers into text, declared on line 17, whose scope has ended - join it before that, or declare text before threads
```

Changing a parameter from `std::string` to `std::string_view` is a common way
to get the first mistake. Writing `to_owned(name)$` captures a copy of the
text whichever of the two `name` is, and `-view-capture-warnings` points out
the captures that need it.

## Moves

A variable is moved only where you write `move x`, so what a line does never
depends on the lines below it. When the last use of a variable copies it and a
move would be cheaper, a warning says so; `copy x` says that a copy is meant.
`move x` that copies is a warning too, and reading `x` after `move x` is an error:

```cpp
#include <iostream>
#include <string>
#include <vector>

send: (inout outbox: std::vector<std::string>, move msg: std::string) = {
    outbox.push_back(move msg);
}

main: () = {
    outbox: std::vector<std::string> = ();
    msg: std::string = "hello";
    send(outbox, move msg);
    std::cout << "sent " << msg << " to " << outbox.size() << "\n";
}
```

```
13:29: error: msg was moved on line 12 and is used here
```

Assign `msg` again and it can be used again. If only some paths moved it, the use
is a warning. `-Werror=copied-last-use` makes the copies errors.

## Arithmetic

With `-checked-arithmetic`, integer overflow stops the program instead of
giving a wrong answer, for unsigned integers too. Code that wraps on purpose
says so:

```sh
cppfrontier -checked-arithmetic -exe demo demo.cpp2 && ./demo
```

```cpp
#include <iostream>

main: () = {
    hash: u32 = 2166136261;
    hash = hash.wrapping_mul(16777619u);
    std::cout << "hash " << hash << std::endl;

    start: u32 = 5;
    stop: u32 = 3;
    elapsed := stop - start;
    std::cout << "elapsed " << elapsed << "\n";
}
```

```
hash 84696351
demo.cpp2(10) int main(): Arithmetic safety violation: integer subtraction overflow
```

## Limits

These checks find bugs; they do not prove a program memory safe as Rust's
borrow checker does. A borrow stored in a global or behind a pointer the
function was not given is not followed, and a function whose body the compiler
cannot see is trusted to do what its signature and markings say. A correct
program is sometimes rejected, and the message says how to restructure it.
A library can describe its own types with a few attributes or a rules file.

## Read more

- [`invalidated-view`](../language/invalidated-view.md): what counts as a
  borrow, what ends one, how to mark your own types, and the limits.
- [`use-after-move`](../language/use-after-move.md),
  [`escaping-store`](../language/escaping-store.md),
  [`checked-arithmetic`](../language/checked-arithmetic.md) and
  [`unsafe`](../language/unsafe.md), a block that turns the run-time checks
  off for a few lines.
- [Safety checks](../LANGUAGE.md#safety-checks): every check and its flag.
