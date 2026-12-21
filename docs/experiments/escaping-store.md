# `escaping-store`

Enable with `-experiment=escaping-store`.
Explores: a stricter rule for an existing check
([`LANGUAGE.md` "Safety checks"](../LANGUAGE.md#safety-checks)).

## What it enables

`invalidated-view` reports a returned value that refers into an object
that ends with the function (`escaping-borrow`). With this experiment it
also reports a store of such a borrow into an object that outlives the
function: the function's object, a namespace-scope, `static` or named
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

The cost: the store is reported wherever it is in the function, so a
borrow stored and taken away again before the function returns,
`views.push_back(s); ...; views.pop_back();`, is reported too. On the
corpus, every report is of that kind (`parameter_holder_last_use` port),
which is why this is an experiment.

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
}
```

```
bad.cpp2:3:5: error: this stores a borrow of s in views, which outlives the function, while s ends with it - store a copy of what it refers to, or capture one ('x$' rather than 'x&$') [escaping-borrow]
```

Without the flag this translates, and `views[0]` refers into `s` after
`remember` returns.

## Rules and diagnostics

- A store is one the check follows into a holder: an assignment, an
  insertion that Clang infers or a body stores, and a Cpp2 function's
  summary of what it stores into its parameters.
- An object ends with the function when it is a local, other than a
  `static` one, a capture or a named return value, or a parameter taken by
  value. What it owns through a smart pointer, `p.get()`, may be moved or
  shared out of it, so it is not taken to end with the function.
- A statement or `for` loop parameter is not one of the function's
  parameters: a store through it is into what it names.
