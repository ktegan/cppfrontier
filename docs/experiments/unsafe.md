# `unsafe`

This is the default language ([`LANGUAGE.md` "Safety checks"](../LANGUAGE.md#safety-checks)),
with no flag.
Explored: a new feature.

## What it enables

`unsafe { ... }` inside a function body is a block translated as if the
`-no-null-checks`, `-no-div-zero-checks`, `-no-subscript-checks` and
`-no-comparison-checks` flags were given for it alone: subscripts are not
bounds-checked, `p*` is not null-checked, `/` and `%` do not check for a
zero divisor, and comparisons are plain Cpp1 comparisons, so a mixed-sign
comparison is accepted. With [`-checked-arithmetic`](checked-arithmetic.md),
its arithmetic is unchecked too. Pointer arithmetic, `p + n`, `p - n`,
`p - q`, `p[i]`, `p++`, `p--`, `p += n`, `p -= n` and `x& + 1`, which is
`pointer-arithmetic` elsewhere, is permitted on any pointer. This covers everything
lexically inside the block, including function expressions, their default
arguments and string interpolations. The checks resume after the closing `}`.

Otherwise the block is an ordinary block. It lowers to a plain Cpp1 block
marked `// unsafe`, its names are local to it, and moves and definite
initialization work in it as in any block.

## Why it is useful

Cpp2 checks every subscript, dereference and division by default. The only
ways to turn a check off are the translator flags (`-no-subscript-checks` and
the others), which apply to the whole file, or rewriting each expression,
for example as Cpp1 text or with a `cpp2::unchecked_*` function. A hot loop
whose bounds are already validated is a common reason to want the checks
off, and it usually needs them off for a few lines, not a file.

An `unsafe` block scopes the opt-out to those lines and marks them in both
the Cpp2 source and the generated Cpp1, so a reviewer can find every place
where the checks are off. The cost is the usual one: inside the block an
out-of-range subscript or a null dereference is undefined behavior again.

## Prior art

- **Rust's `unsafe` blocks** use the same keyword and block form. A Rust
  `unsafe` block permits extra operations, such as dereferencing a raw
  pointer and `ptr.add(n)`; it does not remove checks, and slice indexing
  is still bounds-checked inside it. Here pointer arithmetic is permitted
  too, and the run-time checks are also dropped.
- **C#'s `unchecked` block** turns off integer overflow checking for the
  statements inside it, a scoped opt-out like this one but for arithmetic
  only. C#'s `unsafe` context, like Rust's, permits pointer operations,
  pointer arithmetic included, as this block does.
- **Ada's `pragma Suppress`** (for example `Index_Check` or
  `Division_Check`) removes named runtime checks for a declarative region.
  It is closer in meaning and finer-grained: it names the checks to drop,
  where `unsafe` drops all of them.
- **cppfront** has the file-wide `-no-*-checks` flags and per-expression
  functions such as `cpp2::unchecked_cmp_less`, `unchecked_narrow` and
  `unchecked_subscript`, to which this project adds `unchecked_offset` and
  `unchecked_difference` for pointer arithmetic. The block form is new to
  this project.

## Example

```cpp
#include <iostream>
#include <vector>

mean_product: (a: std::vector<int>, b: std::vector<int>) -> int = {
    assert(a.ssize() == b.ssize());
    sum := 0;
    unsafe {
        i := 0;
        while i < a.ssize() next i++ { sum += a[i] * b[i]; }
    }
    return sum / a.ssize();
}

main: () = {
    a: std::vector<int> = (1, 2, 3);
    b: std::vector<int> = (4, 5, 6);
    std::cout << mean_product(a, b) << "\n";
    e: std::vector<int> = ();
    std::cout << mean_product(e, e) << "\n";
}
```

Inside the block the subscripts and the comparison are plain Cpp1; the
division after it is checked again:

```cpp
    auto sum = 0;
    { // unsafe
        auto i = 0;
        for (; i < CPP2_UFCS(ssize)(a)(); ++i) {
            sum += a[i] * b[i];
        }
    }
    return cpp2::move(sum) / CPP2_ASSERT_NOT_ZERO_OP(CPP2_TYPEOF(cpp2::move(sum)),/,CPP2_UFCS(ssize)(a)());
```

Without the block, the loop body would be
`sum += CPP2_ASSERT_IN_BOUNDS(a, i) * CPP2_ASSERT_IN_BOUNDS(b, i);` and the
condition `cpp2::impl::cmp_less(i,CPP2_UFCS(ssize)(a)())`.

Output. The second call divides by zero, which the check after the block
catches (exit status 1):

```
10
x.cpp2(11) int mean_product(cpp2::impl::in<std::vector<int> >, cpp2::impl::in<std::vector<int> >): Type safety violation: integer division by zero attempt detected
```

## Grammar

```
statement:
    ...
    unsafe-block               // added

unsafe-block:
    'unsafe' compound-statement
```

`unsafe-block` hooks into `statement` in the block parser
(`src/statement_parser.cpp`, `parse_unsafe`).

`unsafe` is a contextual keyword. It is lexed as an identifier, and it
begins a block only at the start of a statement, followed by `{`.
Anywhere else, as in `unsafe := 1;`, `unsafe++;` or `f(unsafe)`, it is an
ordinary name, and so is `__identifier__unsafe`.
The line classifier (`src/source.cpp`) treats a file-scope line beginning
`unsafe {` as Cpp2, so that it is diagnosed instead of passed through.

## Rules and diagnostics

- The block turns off exactly what the four `-no-*-checks` flags turn off,
  plus the `-checked-arithmetic` checks, for everything lexically inside it:
  nested blocks, function expressions and their default arguments, template
  arguments and string interpolations. Nested
  `unsafe` blocks are allowed.
- That includes the translator's mixed-sign comparison check: `i < u` with
  `i: int` and `u: u32` is an error outside the block and a plain Cpp1 `<`
  inside it. Pointer arithmetic (`pointer-arithmetic`) is permitted, on
  any pointer, both the typed check and the check of an address `x& + 1`
  that runs without types. Other diagnostics, such as definite
  initialization, the rejection of a null pointer and `p~`
  (`pointer-bitwise`), still apply.
- The block is a scope like `{ ... }`: names declared in it end at its `}`,
  and last-use moves and definite initialization treat it as a block.

Diagnostics:

- `unsafe-scope`: an `unsafe { ... }` at file, namespace or type scope, or
  as a function's whole body (`k: () = unsafe { m(); };`).

Full entry: [`docs/EXPERIMENTS.md`](../EXPERIMENTS.md#current-experiments).

Tests: [`unsafe.cpp2`](../../tests/ports/experiments/unsafe.cpp2),
[`experiment_unsafe_test.cpp`](../../tests/unit/experiment_unsafe_test.cpp).
