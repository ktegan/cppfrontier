# `escaping-store`

Part of the default language ([`LANGUAGE.md` "Safety checks"](../LANGUAGE.md#safety-checks))
and of `invalidated-view`, off with `-no-escaping-store`.

## What it enables

`invalidated-view` reports a returned value that refers into an object
that ends with the function (`escaping-borrow`). It also reports a store of such a borrow, still there when the function
returns, into an object that outlives the function: the function's object, a namespace-scope, `static` or named
return object, or what an `out` or reference parameter of the function
names. The borrow is any the check follows: an address `x&`, a view of a
local string, a function expression that captures one, and a holder of
any of these, as a `std::function` made from such a function expression.
It only adds diagnostics; the Cpp1 is unchanged.

## Why it is useful

The syntactic `dangling-capture` check reports a function expression
assigned to `this.x` or to an `out` or `inout` parameter, but not one
pushed into a container that outlives the function, nor an address or view
stored there. Each of those leaves the caller an object that refers into
one that has ended.

The cost: a change that may take a store away is taken to, so a store
that a later change keeps, as a `pop_back` that removes another element,
is not reported. invalidated-view takes such a change the other way, as
ending every borrow into the owner; its Limits say why each direction.

## Prior art

- **Rust**: a reference stored into a longer-lived place must outlive it,
  `v.push(&x)` for a `&mut Vec<&i32>` parameter does not compile.
- **Clang's `[[clang::lifetime_capture_by]]`** and
  `-Wdangling-capture` report a temporary's address captured into a
  container by an annotated function.

## Example

```cpp
remember: (inout views: std::vector<std::string_view>) = {
    s: std::string = "a string long enough to live on the heap";
    views.push_back(s);
}

main: () = {
    views: std::vector<std::string_view> = ();
    remember(views);
    _ = views;
}
```

```
bad.cpp2:3:5: error: this stores a borrow of s in views, which outlives the function, while s ends with it - store a copy of what it refers to [escaping-borrow]
```

With `-no-escaping-store` this translates, and `views[0]` refers into `s`
after `remember` returns.

## Rules and diagnostics

- A store is one the check follows into a holder: an assignment, an
  insertion marked `clang::lifetime_capture_by` or that a body stores, and a Cpp2 function's
  summary of what it stores into its parameters, as
  `reg: (inout fs: std::vector<std::function<int()>>, f: std::function<int()>) = { fs.push_back(f); }`
  does for `reg(fs, :() -> int = x&$*;)`: `f` holds a copy of the closure.
  A Cpp1 callee's body that stores a pointer to what an argument reaches
  into another argument's object or what it owns, as
  `void keep(std::vector<int*>& c, int& x) { c.push_back(&x); }` does, or
  into a namespace-scope or `static` object, as `registry.push_back(&x)`
  or `last = &x`, stores a borrow of that argument there unless a later
  statement of the body takes it away, as below (invalidated-view.md,
  Cpp1 calls: body summaries); the message names the object, `in registry`.
  A callee with no body known here may store a borrow of each reference,
  pointer or borrow argument into each other argument it may change, a
  report resting on which is a warning (invalidated-view.md, Severity).
- A store into a namespace-scope object is followed however the object is
  declared or named, `numbers`, `events::seen` or a Cpp1 `registry`.
- A store that a function makes into a namespace-scope or `static` object
  is one its caller makes, of what the arguments and the object refer into
  there: `add: (p: *const int) = { numbers.push_back(p); }` stores a
  borrow of `x` in `numbers` for `add(x&)`, as does a constructor for the
  object it makes, and a member function that stores a function expression
  capturing `this`, for its object. So it is through any number of calls.
- A function takes away what its caller stored in a namespace-scope or
  `static` object when its body, or that of a function it calls, may do so
  on some path, as `drop: () = { if !numbers.empty() { numbers.pop_back(); } }`.
  So does the end of a local whose class has such a destructor, or a
  member or base with one, as a scope guard: neither
  `numbers.push_back(x&)` after `g: clearing = ();`, nor a constructor
  that stores what its own destructor takes away, is reported. Nor is a
  store by a constructor whose class has a destructor that is not known
  here or calls a function with no body known here.
- An object ends with the function when it is a local, other than a
  `static` one, a capture or a named return value, or a parameter taken by
  value. What it owns through a smart pointer, `p.get()`, may be moved or
  shared out of it, so it is not taken to end with the function.
- A statement or `for` loop parameter is not one of the function's
  parameters: a store through it is into what it names.
- A store is reported when some path from it returns from the function
  without taking it away: assigning the place stored into whole, `last =
  "";`, or a change to what holds it that the check takes to invalidate
  borrows of its elements, `views.pop_back();` or `views.clear();`, takes
  it away, unless a marking says the change removes nothing: a member
  marked `cpp2::lifetime_const("addresses")` or
  `cpp2::lifetime_const("handles")`, as the default borrow rules mark the
  insertions of `std::vector`, `std::deque` and the unordered containers
  ([invalidated-view.md](invalidated-view.md), Borrow rules files), so
  `views.push_back(s); views.push_back(t);` keeps the first store. A
  change by a body without such a marking may remove an element, and so
  does one by a Cpp2 function. A store taken away on some path only, as in
  an `if` branch, is reported.
