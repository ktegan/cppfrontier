# `invalidated-view`

Enable with `-experiment=invalidated-view`, and the standard library's
guarantees with `-experiment=invalidation-guarantees` too.
Explores: a new feature.

## What it enables

A flow analysis of each function body, run as a typed check with Clang's
check of the translation, in each instantiation, that follows every
*borrow*: a pointer, reference, view or iterator whose value refers into
another object's storage, either the object itself or what it owns (the
elements of a container, the string of a `std::string`). A use of a borrow
after something may have invalidated what it refers into is an error:

- `invalidated-view` when every path to the use invalidated it,
  `maybe-invalidated-view` when some path did;
- `range-invalidated` for a change to the range of an enclosing `for` loop
  in its body, which invalidates the loop's own iterator.

What invalidates a borrow:

- the end of the scope of the object it refers into;
- a non-const use of an owner the borrow refers into what it owns: a call
  of a non-const member function, an assignment, or passing it `inout`,
  `out` or `move`;
- an explicit `move x`, which moves what `x` owns away, unless `x` is a
  smart pointer (below). A last use that
  Cpp2 moves implicitly is not moved while a borrow of it is used later
  (`move-argument-held` reports it), so it invalidates nothing.

What does not:

- a non-const member function that has a `const` overload of the same
  parameters, an *accessor* such as `operator[]`, `at`, `front`, `begin` or
  `data`: assigning `v[i] = x` changes an element, not the vector;
- a `forward` argument, which the callee may change but which this check
  takes as read;
- a Cpp2 function of this program whose body changes nothing that a borrow
  of its caller refers into: it is summarized from its body, as are its
  result's origins. A virtual function, a function without a body here,
  and a recursive one are taken to invalidate all their non-const
  arguments;
- what an attribute or a borrow rule (below) says a member keeps valid.

A call's own invalidations come before its result is recorded, so `it =
v.erase(it)` leaves `it` valid. Taking `v&` invalidates nothing: the
pointer is a borrow of `v` itself, and a change through it, as
`pv*.push_back(1)`, invalidates the borrows of `v`'s elements as a change
of `v` does.

The generated Cpp1 is unchanged; the experiment only adds diagnostics, and
with `-translate-only`, which does not ask Clang, it adds none.

## Why it is useful

Iterator and reference invalidation is the most common lifetime bug that
survives code review in C++: a `push_back` while an iterator or a pointer
to an element is live, a `std::string_view` of a string that is assigned
again, an insertion into the vector a loop is iterating. Cpp2's other
checks cover temporaries (`dangling-view`) and moves; this one covers a
long-lived owner changed while a borrow of it is live.

## Prior art

- **Rust's borrow checker** forbids any mutation of an object while a
  shared borrow of it is live. This check is narrower: an accessor and a
  member marked `gsl::lifetime_const` do not count as mutation, so element
  assignment through `v[i]` is accepted.
- **The C++ Core Guidelines lifetime profile (P1179)** classifies types as
  Owner and Pointer from their shape and reports a Pointer used after a
  non-const use of its Owner. Its `[[gsl::Owner]]` and `[[gsl::Pointer]]`
  attributes, which Clang implements, are used as they are; its
  `gsl::lifetime_const` marks a non-const member that keeps borrows valid.
- **Clang's `-Wdangling` family** with `[[clang::lifetimebound]]` reports a
  borrow of a temporary; the attribute here also says that a function's
  result borrows from its argument.

## Vocabulary

Each marking is an attribute on a declaration. It can be written in the
source, as the attribute or as the `cpp2borrow.h` macro, or attached by a
borrow rules file (below) to a declaration whose header cannot change.

| Marking | Meaning | Written on | Macro |
|---|---|---|---|
| `gsl::Owner` | the class owns what its borrows refer into; a non-const use of it invalidates them | class | `CPP2_OWNER` |
| `gsl::Pointer` | the class is a borrow: it refers into another object | class | `CPP2_POINTER` |
| `cpp2::value` | neither: the class neither owns nor borrows, whatever its shape | class | `CPP2_VALUE` |
| `clang::lifetimebound` | the result borrows from this parameter (or, on the function, from `this`) | parameter, member function | `CPP2_LIFETIMEBOUND` |
| `gsl::lifetime_const` | the member invalidates no borrow although it is non-const | member function | `CPP2_LIFETIME_CONST` |
| `cpp2::lifetime_const("addresses")` | the member keeps the addresses of what the object owns but may invalidate positions (iterators) | member function | `CPP2_KEEPS_ADDRESSES` |
| `cpp2::invalidates` | the member invalidates every borrow although it is const or an accessor | member function | `CPP2_INVALIDATES` |
| `cpp2::result("positions")` | the result borrows a position, as an iterator does | function | `CPP2_RESULT_POSITIONS` |
| `cpp2::result("addresses")` | the result borrows an element's address, as a reference does | function | `CPP2_RESULT_ADDRESSES` |
| `cpp2::result("none")` | the result borrows nothing | function | `CPP2_RESULT_NONE` |

`gsl::Owner`, `gsl::Pointer` and `clang::lifetimebound` are Clang's own;
cppfrontier registers the others with its Clang, which accepts them as
written. Another compiler does not know them, so a header that is also
compiled elsewhere uses the macros of `cpp2borrow.h`. Each tests
`__has_cpp_attribute`, and where the attribute is not reported, as for the
registered ones even under cppfrontier, spells the same marking as a
`clang::annotate` text, which cppfrontier reads alike; a compiler other
than Clang gets nothing.

```cpp
#include "cpp2borrow.h"

class CPP2_OWNER pool {
public:
    CPP2_LIFETIME_CONST int* add(int x);   // chunks never move
    CPP2_INVALIDATES void compact() const; // moves every element
};
```

Without a marking, a function's result borrows what its type says: a
reference or a pointer borrows an address of what its object or its
`lifetimebound` arguments own, a class that is a borrow a position.

## Borrow rules files

A borrow rules file attaches markings to declarations by name, one per
line: the qualified name of a class, class template or function, for a
function optionally its parameter types in parentheses, then the
attributes, bare or in `[[ ]]`. A parameter type `_` matches any type, and
a parameter may carry `[[clang::lifetimebound]]`. `#` starts a comment.

```
# my_lib's arena keeps its elements in place
my_lib::arena                 gsl::Owner
my_lib::arena::add            gsl::lifetime_const
my_lib::arena::reset          cpp2::invalidates
my_lib::pick([[clang::lifetimebound]] _, [[clang::lifetimebound]] _)
```

`-borrow-rules=file` loads one; it may be repeated. A rule with a
parameter list is preferred over one without; a later rule for the same
declaration replaces an earlier one, and a rule's attributes replace the
ones in the source of the same kind. A file that cannot be read or parsed
is `invalid-borrow-rules`, naming the file and line.

`-experiment=invalidation-guarantees` first loads
[`runtime/borrow-rules.txt`](../../runtime/borrow-rules.txt), the standard
library's guarantees that its declarations do not show, each group citing
its subclause: insertion into a `list`, `forward_list` or associative
container and `swap` keep everything; insertion into an unordered
container, `rehash` and `reserve`, and insertion at either end of a
`deque` keep addresses; `std::min`, `std::max` and `std::clamp` return a
borrow of their arguments; `unique_ptr::release` keeps everything and
returns no borrow. A user's rule for the same declaration replaces the
default one.

## Inference

A class with no rule and no attribute (Clang marks most of the standard
library's itself) is classified by its shape, after P1179:

- an *owner*: it has `begin` and `end`, or a unary `*`, is not an iterator,
  and has a non-trivial destructor, as `std::shared_ptr`; or it has a public
  base or member that is an owner;
- a *borrow*: it has an `iterator_category`, or both `*` and `++`; it has
  `begin` and `end` and no user-provided destructor; it is trivially
  copyable and has `*` or `->`; or it is a closure, or has a trivial
  destructor, and has a member that is a pointer, a reference or a borrow,
  or a base that is a borrow. So a closure that captures by reference is a
  borrow, and `std::weak_ptr`, whose destructor manages what it observes,
  is not;
- otherwise a value.

An owner with a unary `*` and no `begin`, a smart pointer, owns one object
elsewhere: moving it transfers that object, so `move p` does not invalidate
`p.get()`.

## Example

A program that this check rejects, and that without the flag translates
and runs into undefined behavior:

```cpp
grow: (inout v: std::vector<int>) = { v.push_back(1); }

main: (args) = {
    v: std::vector<int> = (1, 2, 3);
    p := v[0]&;
    v.push_back(4);
    std::cout << p* << "\n";                  // line 7
    s: std::string = "a string long enough to live on the heap";
    sv: std::string_view = s;
    s = "other";
    std::cout << sv << "\n";                  // line 11
    it := v.begin();
    grow(v);
    std::cout << it* << "\n";                 // line 14
    for v do (e) { v.push_back(e); }          // line 15
    q := v[0]&;
    if args.ssize() > 1 { v.clear(); }
    std::cout << q* << "\n";                  // line 18
}
```

```
bad.cpp2:7:18: error: p refers into v, which 'v.push_back(4)' on line 6 may invalidate [invalidated-view]
bad.cpp2:11:18: error: sv refers into s, which 's="other"' on line 10 may invalidate [invalidated-view]
bad.cpp2:14:18: error: it refers into v, which 'grow(v)' on line 13 may invalidate [invalidated-view]
bad.cpp2:15:20: error: 'v.push_back(e)' changes v, the range of the enclosing for loop over v, which invalidates its iteration [range-invalidated]
bad.cpp2:18:18: error: q refers into v, which 'v.clear()' on line 17 may invalidate, on some path to here [maybe-invalidated-view]
```

Accepted: element assignment, an erase loop that takes `erase`'s result,
and with `invalidation-guarantees`, a map's insertion:

```cpp
main: () = {
    v: std::vector<int> = (1, 2, 3, 2);
    p := v[0]&;
    v[1] = 5;
    std::cout << p* << "\n";
    it := v.begin();
    while it != v.end() {
        if it* == 2 { it = v.erase(it); }
        else { it++; }
    }
    m: std::map<int, int> = ();
    m[1] = 10;
    r := m[1]&;
    m[2] = 20;
    std::cout << r* << "\n";
}
```

## Limits

- A borrow follows member paths at each level, `p*.a` apart from `p*.b`,
  but not which element: a borrow of `grid[1][0]` is invalidated by
  `grid[0].push_back(x)`.
- A borrow stored into a longer-lived object (a member, a capture, a
  container of views) is not followed beyond the function that stores it.
  So taking `v&` is a gap where the pointer escapes: after `h.target =
  v&`, a call `h.grow()` that changes `v` through it invalidates nothing.
- A borrow returned from a function borrows what the function's summary
  says on any path, not per path.

## Diagnostics

- `invalidated-view`: `p refers into v, which 'v.push_back(4)' on line 6
  may invalidate`, or `... declared on line N, whose scope has ended`, or
  `... which 'move v' on line N moves from`.
- `maybe-invalidated-view`: the same, `on some path to here`.
- `range-invalidated`: `'v.push_back(e)' changes v, the range of the
  enclosing for loop over v, which invalidates its iteration`; with a
  callee that only may change it, `may change`.
- `invalid-borrow-rules`: `file:line: message` for a rules file.
