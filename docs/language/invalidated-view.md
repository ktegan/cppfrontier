# `invalidated-view`

Part of the default language ([`LANGUAGE.md` "Safety checks"](../LANGUAGE.md#safety-checks)),
off with `-no-invalidated-view`. It reads the standard library's markings
unless `-no-default-borrow-rules`.

## What it enables

A flow analysis of each function body, run as a typed check with Clang's
check of the translation, in each instantiation, that follows every
*borrow*: a pointer, reference, view or iterator whose value refers into
another object's storage, either the object itself or what it owns (the
elements of a container, the string of a `std::string`). A use of a borrow
after something may have invalidated what it refers into is an error:

- `invalidated-view` when every path to the use invalidated it,
  `maybe-invalidated-view` when some path did, or when it changed one of
  several objects the borrow may refer into;
- `range-invalidated` for a change to the range of an enclosing `for` loop
  in its body, which invalidates the loop's own iterator, or to what the
  coroutine it iterates reads.

What invalidates a borrow:

- the end of the scope of the object it refers into;
- a non-const use of an owner the borrow refers into what it owns: a call
  of a non-const member function, an assignment, or passing it `inout`,
  `out` or `move`;
- an explicit `move x`, which moves what `x` owns away, other than what a
  smart pointer, `x` or one it owns, owns (below). The standard promises
  that a container's elements stay where they are when it is swapped
  ([container.reqmts]), not when it is moved (LWG 2321 asks for that and
  is open), so `move v` of a `std::vector`, `move o` of a
  `std::optional<std::vector<int>>` and growing a
  `std::vector<std::vector<int>>`, which moves its elements, invalidate
  the borrows of the inner vectors' elements too. A last use that
  Cpp2 moves implicitly is not moved while a borrow of it is used later
  (`move-argument-held` reports it), so it invalidates nothing.

What does not:

- a Cpp1 function whose body changes no structure (below), such as
  `operator[]`, `at`, `front`, `begin` or `data`: assigning `v[i] = x`
  changes an element, not the vector;
- a `forward` argument to a function whose body is not known here, which
  the callee may change but which this check takes as read;
- an owner passed to a reference parameter of a type that is not an
  owner, as a `std::string` to `push_back(std::string_view&&)`: the
  parameter binds a converted temporary, which is what the callee changes;
- a Cpp2 function of this program whose body changes nothing that a borrow
  of its caller refers into: it is summarized from its body, as are its
  result's origins and the borrows it stores. The result refers into what
  each `return` or expression body's value does, converted to the
  declared result type, so `-> std::string_view = { return s; }` refers
  into what `s` owns. A summary names the members
  it changes, so a method that changes only `a` keeps the borrows of
  member `b` valid. A call of a virtual function that may run an
  override is summarized as the union of its own body and its overriders'
  when the program defines all of them, as when its class is declared in
  the translated file rather than in a header that other code may
  include. Functions that call each other are summarized together, until
  another reading of their bodies adds nothing. Otherwise, and for a
  function without a body here, a call is taken to invalidate all its
  non-const arguments;
- what an attribute or a borrow rule (below) says a member keeps valid.

A call of a virtual function runs only that function's body, in Cpp2 code
and in a Cpp1 body alike, when the function or the class of its object is
`final`, or when its object is a local, a parameter or a member of class
type, not a reference or a pointer, whose dynamic type is its declared
type: `w.refresh()` for `w: widget = ()`. Otherwise it may run an
override.

A call's own invalidations come before its result is recorded, so `it =
v.erase(it)` leaves `it` valid. Taking `v&` invalidates nothing: the
pointer is a borrow of `v` itself, and a change through it, as
`pv*.push_back(1)`, invalidates the borrows of `v`'s elements as a change
of `v` does. The same holds through a pointer parameter, a pointer member
of `this`, a capture of a function expression and a pointer stored in
another object: what the callee changes through them is what its caller's
arguments point to. A pointer to a pointer refers into what that pointer
does, so `pp := p&` with `p := v&` makes `pp**.push_back(1)` a change of
`v`, after P1179's psets of psets. An `in`, `inout` or `forward`
statement parameter refers to its argument's object, as a reference does,
so `(inout w := v) { w.push_back(3); }` is a change of `v`; a `copy` one
is an object of its own, and `(move w := (move v))` moves from `v`.

### Names bound by patterns

A name that a condition, an `inspect` alternative or a let-else binds is a
reference into the subject: to the value a `std::variant`, `std::optional`,
`std::any` or `@adt` type holds, to the object itself for a downcast, a
value pattern or a tuple pattern's elements. A change that ends that value
is reported at the next use of the name, also when it is made in a later
`&&` operand or in a guard:

```cpp
if v is std::string as s {
    v = 42;
    std::cout << s;     // error: s refers into v, which 'v = 42' ... may invalidate
}
```

A change of the value through the name, `s = "x"`, keeps the name valid and
ends the borrows of what the value owns. Destructured names are apart from
each other: a change of `b` keeps the borrows of `a`. A copy, `c := s;`, is
an object of its own, as is the value that a pattern converts the subject to
and the result of an `inspect`, which is a borrow only when its type is, as
in `r := inspect v -> std::string_view { is std::string as s = s; ... };`.

A destructuring `(a, b) := x;` copies `x`, so its names refer into nothing
but what borrows among the values do: after `(it, ok) := m.insert(e);`,
`m.clear()` invalidates `it`.

A use of a reference to a borrow is a use of the borrow: with a
`std::string_view` member that refers into `s`, a change of `s` invalidates
`text` in `if entry is (text, count)`, as it does `x` in
`for views do (x)`. Assigning `text` another view is not such a use, but a
write to a name whose object has ended is.

### Borrows held by other objects

A *holder* is an object with borrows among its parts: a Cpp2 type or
aggregate with a pointer or view member, a closure, a container of views,
or a `std::function`, `std::move_only_function`, `std::copyable_function`
or `std::any`, which holds a copy of a value whose type it does not name.
The check follows what each local holder's borrows refer into:

- storing into a part of it, `h.target = v&` or `views[0] = s`;
- initializing an aggregate, `r: record = (s, t)` or `record(s, t)`: each
  item initializes the member it does, in order, so a `std::string_view`
  member made from `s` refers into `s`'s data and a `std::string` member
  made from it holds a copy;
- constructing it: it holds what its constructor's body stores into its
  pointer and reference members, so `a: adder = (w)`, with a Cpp1
  constructor `adder(std::vector<int>& x) : v(x) {}`, holds `w`, as
  `b: padder = (w&)` does, and `t := std::span<int>(w)` holds `w`'s
  elements. A store into what a member owns counts too, as
  `ps.push_back(p)` into a `std::vector<int*>` member. `T(x)` that
  converts `x` by a conversion function to a class marked `gsl::Pointer`,
  as `std::string_view(s)`, refers into what `x` refers into, or into the
  data of an owner `x`, as a borrow constructed from it does. A constructor whose
  body is not known here, or that stores elsewhere, may keep each argument
  it takes by non-const reference or pointer, and a borrow constructed
  from an owner views the owner's elements, as `std::span` does; for a
  class not marked `gsl::Pointer` these are assumed (Severity);
- a call that keeps an argument, as `views.push_back(s)` or `m[s] = 1` on
  a container of views: a parameter marked
  `[[clang::lifetime_capture_by(this)]]` or another parameter, which the
  default borrow rules write for the insertions of the standard containers;
- a Cpp2 function that stores a borrow of its parameter into its object or
  another parameter, as `set: (inout this, p: *T) = { target = p; }`, from
  its summary, and a function expression that it returns or stores holds
  what its captures do, `this` included. An argument converted to a borrow parameter's type, as a
  `std::string` given to `sv: std::string_view`, is a borrow of the
  argument made by that conversion, so what the function keeps or returns
  of `sv` refers into the string;
- a call of a Cpp1 coroutine, a function whose body Clang has and uses
  `co_await`, `co_yield` or `co_return`: its frame keeps its object and the
  object that each reference parameter binds, which its body reads when it
  runs, and what a parameter taken by value refers into, so the result, as
  a `std::generator`, holds them, as does a copy of it or the result of a
  Cpp2 function that returns one. Any change to an object the frame keeps
  by reference, or to a part of it, while the result lives ends the result,
  before its first resume too: a change of its structure, as
  `s.push_back(c)` in `for chars(s) do (c)`; an assignment or increment of
  it or of a part, `s = "y"`, `s[0] = 'z'` or `n++`; and passing it or a
  part to an `inout`, `out` or `move` parameter, or to a Cpp1 non-const
  reference parameter or pointer to non-const. A member function call on
  it changes it as its body or borrow rule says, so reading `s[0]` or
  `s.size()` does not. So `k := chars(s); s = "y"; for k` and a change of
  `s` inside `for chars(s)` are reported, with the fix: take the parameter
  by value, or do not change the argument while the result lives.
  `view_chars(s)` for a `std::string_view` parameter holds `s`'s data,
  which `s = "y"` invalidates and `s[0] = 'z'` keeps. Returning either
  result from the function that declares `s` is `escaping-borrow`;
- a function expression, whose closure refers into what its captures'
  values do: `x&$`, or a view captured as `sv$`. A call of the closure in
  the function that made it maps each capture to what its own expression
  referred into, so a closure that pushes through `out&$*` while iterating
  `items&$*` changes `out`, not `items`. A `std::function`,
  `std::move_only_function`, `std::copyable_function` or `std::any` made
  from a value holds a copy of it, and so what it refers into; one that a
  Cpp1 call returns holds what the call's body puts in it, and nothing of
  its operands when no body is known. A copy of one that a
  callee stores, as `fs.push_back(f)` for an `in std::function` parameter
  `f`, holds what `f`'s value does, so `reg(fs, :() = x&$*;)` stores a
  borrow of `x`. A function expression that its body calls through its
  parameter `self` has the same captures as the one that calls it;
- an object of a class marked `cpp2::runs`, as a `std::jthread`, a
  `std::thread` or the `std::future` of a `std::async`: it uses what it
  holds until it ends or a member marked `cpp2::finishes`, as `join` or
  `get`, is called. So a change of `x`, or the end of its scope, between
  `t: std::jthread = (:() = { use(x&$*); });` and the end of `t` is
  reported with no later use of `t`. `t.detach()` stores what `t` holds
  where it outlives the function (`cpp2::stores("global")`).

A use of a holder after what its borrows refer into is invalidated is
reported as a use of a borrow is, except where it uses none of them: a
member that is not a borrow, `h.count`, or, for a holder that is not itself
a borrow (Inference), as a container of views, a member function call whose
result borrows nothing other than `operator()`, `views.size()` or
`views.clear()`. Reading an
element, `views[0]`, iterating it, copying it, passing it and calling a
closure, also through a `std::function`, `g()`, are uses. An element read from it, `sv := views[0]`, refers into
what the holder's borrows do. A holder's part is stored into without
forgetting what its other parts hold, so `h.target = v&; h.target = w&;`
still holds `v`. Giving the whole object a new value forgets what it held:
an assignment, `views = ();`, or a call of a function marked
`clang::reinitializes` or `cpp2::reinitializes` for it, `views.clear()`
or `views.assign(b, e)`, which then holds only what that call stores.

### Cpp1 calls: body summaries

A Cpp1 function's declaration does not say whether a non-const call
changes the structure of what its object owns, as `push_back` does, or
only returns a writable part of it, as `operator[]` does, nor whether a
const one changes a `mutable` member. P1179's default takes every
non-const call on an owner to invalidate, so `v[i] = x` would end every
borrow into `v`. The check instead reads the body Clang has of the
function the call resolves to, const or not: an inline function, or a
template's member as instantiated, the standard library's included. One
rule, applied recursively through the callees' bodies, says which places
of each operand a body changes the structure of: its object, what a
reference parameter binds, and what a pointer parameter points to.

A place is at a *depth* of the operand: the number of pointers followed
from it. Its members through `.`, a local reference or pointer to one and
a reference or pointer a callee returns to one are at the same depth;
`*`, `->` or `[]` on a pointer it holds, `[]` on an array, and a
reference member's object are one deeper, since a reference member is a
pointer that is never null; what a pointer parameter points to is at
depth 1. A place is also in a member: at depth 0, the member its `.` path
names, as `cache` or `items`; a class marked `gsl::Owner` is one place
throughout. A place one deeper keeps that member when the pointer
followed is one an owner holds, which points into what the owner owns
(the elements of `v` in `v.items`). Any other pointer may point
anywhere, its own object's members included: a change past it is of all
the operand at its depth and all the operand holds and, when what changes
may own anything (an owner, or a class with one), of all the operand
owns, as a change to each of its members would be. An element write
through it, `*p = x` on an `int*`, owns nothing and changes no more.

A local constructed in the body holds what its constructor's body stores
from its arguments into it, by the same rule as a holder in Cpp2 code
(above): past a pointer it holds is that argument's place, and a change to
the local's own members is not a change of an operand. So `pair_ref h(x,
y)`, whose constructor stores both references, holds both, and a change
through it changes both. A constructor whose body is not known here, or
that stores elsewhere, may keep each argument it takes by non-const
reference or pointer, and each one it takes by reference whose type can
reach an object of a type the class refers to, so the local holds those,
assumed. A body changes the structure of a place when:

- it assigns to the place, as `_M_impl._M_finish`, or increments it;
- it calls a member function on the place, or passes it to a reference or
  pointer parameter, whose own body changes what it is given, at the
  place's depth plus that callee's and in its member;
- it ends the lifetime of what a place points to, by `delete` or an
  explicit destructor call: a change one shallower, at the pointer;
- a call that runs no body known here changes what it is given by
  non-const reference or pointer at the place itself: a callee without a
  body, a call through a function pointer, a recursive call, a virtual
  call that may run an override (above), and a call deeper than 24 bodies; a
  summary that needed one keeps that answer. A const member function
  among them changes only its object's `mutable` members that are or hold
  an owner, as `mutable std::vector<int> memo`. A builtin, which has no body, changes nothing it
  takes by reference and returns its first argument, as `std::move`,
  `std::forward` and `std::addressof` do. A defaulted function's body is
  the one Clang defines for it, as a defaulted `operator=`.

A change may end the lifetimes of what the place owns unless it only
moves it or points elsewhere: an assignment or increment points the place
elsewhere, and so does ending an object the body has moved from, given as
an xvalue to an rvalue reference parameter, as relocating an element
constructs a new one from `std::move(*old)` and destroys the old one; a
replaceable global `operator delete` frees storage without running a
destructor. Such a change keeps the borrows of what a handle owns
(Inference), and so does a Cpp2 function's change of the same kind.

A lambda's body is read as part of the body that writes it, its captures
being that body's objects; a generic lambda's are the bodies of its call
operator's specializations, which are what runs.

A change at depth *d* of a member of an owner invalidates the borrows of
what that member owns *d* + 1 owners deep, and keeps the shallower ones
and the other members': writing through the pointer the object holds, as
`*(_M_start + n) = x`, is a change at depth 1, which keeps the borrows of
the elements; `p->push_back(x)` through a `std::unique_ptr<std::vector<T>>`
member is a change at depth 1 of the vector it owns, which invalidates
the borrows of the vector's elements but not of the vector; a const
getter that locks a `mutable std::mutex` member changes the mutex, which
keeps the borrows of the other members. A change at depth *d* ≥ 1
through a pointer or a borrow argument, or through a pointer that may
point anywhere, is a change at depth *d* − 1 of what it refers into,
following a pointer it points to as P1179's pset of a pset does; a change
at depth 0 changes only the pointer. So `operator[]`, `at`, `front`,
`begin`, `data`, `std::get` and `std::array::fill` keep borrows;
`push_back`, `clear`, `reserve`, a map's `operator[]` and
`optional::reset` invalidate them, and so does a const getter that fills
a `mutable` cache, which invalidates the borrows of the cache. A
copy-on-write container's non-const `begin()`, which may copy shared
storage first, assigns its storage member, so it invalidates. A summary keeps every
place it changes, so `v.push_back(n); ++count;` through a reference
member `v` changes what the object holds as well as the object.

A body that stores a pointer to what one operand reaches into a place of
another, as `target = &v` in a member function, keeps it: the caller's
object then holds a borrow of the argument, and a later change through
it, `c.add(x)` with `target->push_back(x)`, changes the argument. A
constructor's stores into its object's members say what the object it
constructs holds (above). A pointer that a callee's body stores, as
`c.push_back(&x)`, is one from what the pointer points to, also when it is
a temporary bound to a reference parameter. A body that stores one into a
namespace-scope or `static` object, as `registry.push_back(&x)`, stores
a borrow of the argument where it outlives the caller (`escaping-store`),
unless a later statement of the body takes it away, as for `escaping-store`
in Cpp2 code: assigning the place stored into whole, `last = nullptr`, or
a change that may end the lifetime of what that place owns and stores
nothing, `registry.pop_back()`. A constructor's stores into such an object
are not followed, since its destructor commonly takes them away, as a
scope guard's does. The check follows no other use of that object.

A call is decided by its rule in a borrow rules file, then the markings
on its declaration (`gsl::lifetime_const`, `cpp2::invalidates`), then its
body, also where another body makes the call: a function whose body calls
`m.insert(x)` on a `std::map&` keeps the map's borrows. Bodies cannot show what a library guarantees beyond the code, as a
map's insertion keeping existing nodes in place; the rules file says it.
A summary is made once per function, and only for a call on an owner
that a live borrow refers into. A Cpp2 function of this program is
summarized by the check itself, from its Cpp2 body, with the members it
changes and how many owners deep.

A public member function of an owner may return a reference, pointer or
iterator whose place its body does not show, as a hash table's `m[k]`. The
result then refers to what the owner owns, an element, so `m[k] = x` in a
body keeps the borrows of `m`'s other elements.

Placement new, as `std::construct_at` does, initializes the object its
address points to: a pointer it initializes stores a borrow there, so
`ps.push_back(p)` stores `p` into what `ps` owns, and a constructor it
runs constructs that object.

Limits of the rule: depth counts pointers followed, while an owner's
levels count owners, so a value held inline, as in an `std::optional` or
a `std::array` member, is one level shallower than its depth says, and a
change to it invalidates a level more than it must. A const member function without a body here
that changes a member that is not an owner, as a reference count through
a pointer, keeps borrows; mark it `cpp2::invalidates`, in the source or a
rules file.

The generated Cpp1 is unchanged; the check only adds diagnostics, and
with `-translate-only`, which does not ask Clang, it adds none.

### What a call's result refers into

One rule says what a call's result refers into, its *origin*, for
`invalidated-view`, `dangling-view` and `exclusivity` alike: the places of
the call's object and arguments that its reference binds, its pointer
points to or its borrows refer to. The first that applies decides:

1. its rule in a borrow rules file, then the markings on its declaration:
   `cpp2::result("none")` refers into nothing, `clang::lifetimebound`
   into the operands it marks, and a member marked `cpp2::result` into its
   object;
2. the body of the function: Clang's for a Cpp1 function, the check's
   own summary for a Cpp2 one;
3. with no body known here, P1179's default: the object of a member
   function, and each argument of a parameter that is a reference, a
   pointer to an object or a class that refers, whose type can reach an
   object of a type the result refers to: has one as a part, or as a part
   of what it points to, through its members and template arguments. So
   `i` of `int& at(std::vector<int>& v, std::size_t i)` and a
   `std::string` key of a function returning a map's iterator are not in
   it; a pointer to `void` or to a polymorphic class may reach anything,
   and a byte view's result, `char*` or `std::byte*`, any class. A report
   that rests on it is a warning (Severity).

Only a result that is a reference, a pointer to an object or a class that
refers has an origin. A body's is what each `return` statement's value
refers to among the operands' places, by the rule of body summaries
(above), through the callees' bodies to the same depth: `return v[0];`
and `return items_;` refer into the object, `return v.data();` into what
`v` owns, `return first(v);` into what `first`'s result does. A returned
class that refers, as a `std::string_view` or an iterator, refers to what
its constructor's body stores into it, to what the call that makes it
refers to, or, for an aggregate, to what its members do. A local or
by-value parameter refers to what its initial value and each plain
assignment `x = v` to it do; `p += n` of a pointer stays in what `p`
points into. A value that is none of the operands', as `&global`,
`new int(1)`, a string literal or a local's member, refers into none of
them. A value the rule does not follow, as a call through a function
pointer or a local that a non-const reference argument may change,
refers into what the default says, assumed when a call that runs no body
known here made it.

A result at depth *d* of an operand, in its member `m`, is in what that
member owns *d* owners deep; in an owner, or in a place not known
exactly, at least one.

## Why it is useful

Iterator and reference invalidation is the most common lifetime bug that
survives code review in C++: a `push_back` while an iterator or a pointer
to an element is live, a `std::string_view` of a string that is assigned
again, an insertion into the vector a loop is iterating. Cpp2's other
checks cover temporaries (`dangling-view`) and moves; this one covers a
long-lived owner changed while a borrow of it is live.

## Prior art

- **Rust's borrow checker** forbids any mutation of an object while a
  shared borrow of it is live. This check is narrower: a call whose body
  only writes elements and a member marked `gsl::lifetime_const` do not
  count as mutation, so element assignment through `v[i]` is accepted.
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
| `gsl::lifetime_const` | the function invalidates no borrow of its object or arguments although it is non-const or takes them by non-const reference or pointer | function | `CPP2_LIFETIME_CONST` |
| `cpp2::lifetime_const("addresses")` | the member keeps the addresses of what the object owns but may invalidate positions (iterators) | member function | `CPP2_KEEPS_ADDRESSES` |
| `cpp2::lifetime_const("handles")` | the member may move what the object owns but ends none of it, so it keeps the borrows of what handles among it own (Inference) | member function | `CPP2_KEEPS_HANDLES` |
| `cpp2::invalidates` | the member invalidates every borrow although it is const or its body changes no structure | member function | `CPP2_INVALIDATES` |
| `cpp2::result("positions")` | the result borrows a position, as an iterator does | function | `CPP2_RESULT_POSITIONS` |
| `cpp2::result("addresses")` | the result borrows an element's address, as a reference does | function | `CPP2_RESULT_ADDRESSES` |
| `cpp2::result("none")` | the result borrows nothing | function | `CPP2_RESULT_NONE` |
| `cpp2::stores("none")` | the function stores no borrow of an argument into another or its object | function | `CPP2_STORES_NONE` |
| `cpp2::stores("global")` | the member hands what its object refers to to something that may use it for the rest of the program, as `std::thread::detach` does | member function | `CPP2_STORES_GLOBAL` |
| `cpp2::erases` | the class holds a copy of a value of a type it does not name, as `std::function` does: it does not refer itself, but what it is made from may | class | `CPP2_ERASES` |
| `cpp2::runs` | as `cpp2::erases`, and the object uses what that value refers to until it ends or a member marked `cpp2::finishes` is called, as a `std::jthread` does | class | `CPP2_RUNS` |
| `cpp2::finishes` | after the call, an object of a class marked `cpp2::runs` uses nothing | member function | `CPP2_FINISHES` |
| `cpp2::aliasing_index` | different indexes may name the same element, as in a ring buffer that indexes modulo its size | `operator[]` | `CPP2_ALIASING_INDEX` |
| `clang::reinitializes` | the member gives its object a new value whatever the old one was; read by [`use-after-move`](use-after-move.md) and this check | member function | |
| `cpp2::reinitializes` | the function gives this argument a new value whatever the old one was; read by `use-after-move` and this check | parameter | `CPP2_REINITIALIZES` |
| `cpp2::takes_ownership` | the function ends the lifetime of what this pointer parameter points to, now or through the owner it makes or changes | parameter | `CPP2_TAKES_OWNERSHIP` |

`gsl::Owner`, `gsl::Pointer`, `clang::lifetimebound`,
`clang::lifetime_capture_by` and `clang::reinitializes` are Clang's own;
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

Without a marking, a function's result refers into what its body
returns, or with no body known here into its object and its reference,
pointer and borrow arguments (What a call's result refers into): a
reference or a pointer result borrows an address of what they own, a
class that is a borrow a position. A
pointer argument to an owner is borrowed as a reference to it is: what
`std::get_if<0>(v&)` returns borrows the alternative inside `v`, which
`v = x` invalidates.

## Borrow rules files

A borrow rules file attaches markings to declarations by name, one per
line: the qualified name of a class, class template, member type or
function, for a function optionally its parameter types in parentheses,
then the attributes, bare or in `[[ ]]`. `#` starts a comment.

```
rule       := name [ "(" [ parameter { "," parameter } ] ")" ] { attribute }
parameter  := [ "[[" parameter-attribute { "," parameter-attribute } "]]" ] type
parameter-attribute := "clang::lifetimebound" | "clang::lifetime_capture_by(this)"
                     | "cpp2::takes_ownership" | "cpp2::reinitializes"
```

A name is written without template arguments and without the library's
inline namespaces (`__cxx11`, `__1`, `__debug`, `_V2`). A rule needs an
attribute or a parameter attribute. In a parameter type, written as Clang
spells the declaration's (`const _CharT *`) with spaces ignored, a `_`
that is not part of a name matches any text: `_` any type, `_*` any
pointer type, `_(&)[_]` a reference to any array. A rule for a member
type, as `std::vector::iterator gsl::Pointer`, marks the class the type
names; when it names a specialization of a class template, as libstdc++'s
`__normal_iterator<T*, vector<T>>`, it marks the template, and a member
type that depends on the class template's arguments marks the class it
names in each specialization. A rule for a member function names the
class of the object a call is on, also where that class inherits the
member: for `m.insert(x)` on a `std::flat_map` `m`, whose `insert`
libstdc++ declares in a base, the rule `std::flat_map::insert` applies,
before a rule naming the base's member. `clang::lifetime_capture_by(this)` on a
member function marks each of its reference parameters to a pointer, a view
or another type that may refer into an object, as a function expression, unless the source marks one of its parameters; a
forwarding parameter, `T&&` of the function template's own `T` or each
parameter of a pack `Args&&...`, is one
from whose argument the member makes an element of its object, so the
object keeps what the `value_type` of its class (or of a base) made from the
argument refers into: `insert(K&&)` of a `std::flat_set<std::string_view>`
given a `std::string` keeps a view of the string's data, and
`insert_or_assign(1, sv)` of a `std::map<int, std::string>` keeps nothing.
An iterator that a member function template takes by value, or a range that
one takes as a forwarding parameter, gives the object copies of its
elements: `v.insert(v.end(), b, e)` and `v.append_range(t)` keep what those
elements refer into or, when `v` holds views made from owners, as
`std::string_view`s from strings, a borrow of the owners. On a constructor
the marking says the same of the object it makes.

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

The markings, written in the source or from a rules file, are facts of
the declarations for every check that reads Clang's, with or without this
check: a class marked `gsl::Pointer` is a view to `dangling-view`
too, a `clang::lifetimebound` parameter is one that a result borrows, and
a function marked `cpp2::result("none")` returns no borrow of a
temporary.

The typed checks first load
[`runtime/borrow-rules.txt`](../../runtime/borrow-rules.txt), unless
`-no-default-borrow-rules`: the markings of the standard library (next
section), and its guarantees that its declarations do not show, each
group citing its subclause: insertion into a `list`, `forward_list` or associative
container and `swap` keep everything; insertion into an unordered
container, `rehash` and `reserve`, and insertion at either end of a
`deque` keep addresses; the insertions of a `vector`, and `insert`,
`emplace` and `insert_range` of a `deque`, remove no element, so they
keep what handles among the elements own; `std::min`, `std::max` and `std::clamp` return a
borrow of their arguments; `unique_ptr::release` keeps everything and
returns no borrow; the constructors and `reset` of `unique_ptr` and
`shared_ptr` from a pointer, `free`, `realloc`, `destroy_at`, `destroy`
and `destroy_n` take ownership of what their pointer argument points to.
A user's rule for the same declaration replaces the default one; a user's
files load with or without the defaults. Without the defaults, a standard
class or function has only the markings a rules file gives it: a standard
iterator is still a borrow by its shape (Inference), and
`basic_string_view`, `span`, `reference_wrapper`, `initializer_list` and
`subrange` still refer to what they view.

## The standard library's markings

Clang infers markings for the standard library itself, which it marks as
implicit attributes; the typed checks do not read them, so that what they
report does not change with Clang's version. The default rules write the
same markings, those of Clang 21 (`Sema::inferGslOwnerPointerAttribute`,
`inferGslPointerAttribute`, `inferLifetimeBoundAttribute` and
`inferLifetimeCaptureByAttribute`); an attribute written in the source,
in a standard header or the program's, is read:

- `gsl::Owner` on the class templates `std::any`, `array`, `basic_regex`,
  `basic_string`, `deque`, `forward_list`, `list`, `map`, `multimap`,
  `multiset`, `optional`, `priority_queue`, `queue`, `set`, `stack`,
  `unique_ptr`, `unordered_map`, `unordered_multimap`,
  `unordered_multiset`, `unordered_set`, `variant` and `vector`;
- `gsl::Pointer` on `std::basic_string_view`, `reference_wrapper`,
  `regex_iterator` and `span`, and on the class that a member type named
  `iterator`, `const_iterator`, `reverse_iterator` or
  `const_reverse_iterator` of `std::array`, `basic_string`, `deque`,
  `forward_list`, `list`, `map`, `multimap`, `multiset`, `set`,
  `unordered_map`, `unordered_multimap`, `unordered_multiset`,
  `unordered_set` or `vector` names, as libstdc++'s `__normal_iterator`,
  `_Rb_tree_iterator`, `_Deque_iterator` and `std::reverse_iterator`;
- `clang::lifetimebound` on the first parameter of `std::move`,
  `std::forward`, `std::forward_like`, `std::move_if_noexcept`,
  `std::as_const`, `std::addressof`, `std::__addressof` and
  `__builtin_addressof`, on the pointer parameter of a
  `std::basic_string_view` constructor and on the array reference
  parameter of a `std::span` constructor;
- `clang::lifetime_capture_by(this)` on each reference parameter to a
  pointer or a `gsl::Pointer` class of the member functions `insert`,
  `insert_or_assign`, `push`, `push_front` and `push_back` of the standard
  containers, container adaptors and `basic_string`, and of the
  `operator[]` of `std::map` and `unordered_map`, unless one of its
  parameters has the attribute written. Clang marks these members of
  every class in `std`; the rules name the standard classes, and a rule
  applies to a member the class inherits, as libstdc++'s `flat_map` does
  its `insert` (Borrow rules files). Beyond Clang's inference, the rules
  mark the emplacing members of the same classes alike, `emplace`,
  `emplace_back`, `emplace_front`, `emplace_hint`, `emplace_after` and
  `try_emplace`, whose element is made from each forwarding argument, so
  `v.emplace_back(s)` into a `std::vector<std::string_view>` keeps a view
  of `s`'s data as `v.push_back(s)` does. They also mark `std::any`,
  `function`, `move_only_function` and `copyable_function`
  `cpp2::erases`, and mark `clang::lifetime_capture_by(this)` the
  constructors of the standard containers and the members that copy a
  range, `assign`, `assign_range`, `append_range`, `prepend_range`,
  `insert_range` and `insert_range_after`.

## Inference

A class with no rule and no attribute is classified by its shape, after
P1179:

- an *owner*: it has `begin` and `end`, or a unary `*`, is not an iterator,
  and its destructor releases something, as `std::shared_ptr`; or it has a
  public base or member that is an owner;
- a *borrow*: it has an `iterator_category`, or both `*` and `++`; it has
  `begin` and `end`; it is trivially copyable and has `*` or `->`; or it is
  a closure, or has a destructor that releases nothing, and has a member
  that is a pointer, a reference or a borrow, or a base that is a borrow.
  So a closure that captures by reference is a borrow, and `std::weak_ptr`,
  whose destructor manages what it observes, is not;
- otherwise a value.

A destructor *releases something* when it is a standard class's non-trivial
one, or its body, or that of a member function it calls on its object,
reads a member of the object, other than to assign it, or hands on the
object itself, as `registry.remove(this)` does; or when a member's or
base's destructor does. One with no body known here is taken to. So
`~view() {}`, `~view() { p = nullptr; }` and one that only logs a message
release nothing, and a class does not become an owner by declaring one.

A type *refers*, may borrow an object it does not own, when it is a
reference, a pointer to an object or a borrow class; an owner refers when
a type argument does or, for a handle, what its `*` refers to does, and an
inferred owner also when a member or base does, other than a pointer it
manages; a standard class other than an iterator or a range refers when a
type argument does; another class refers when a member or base does
(LANGUAGE.md Lifetimes); a class with no data, as `std::allocator`, does
not refer. An owner *manages* its pointers when its user-provided
destructor reads a member that refers, or may, as above, or when the
destructor of a member or base of a class not in the standard library does,
whose own pointers are then managed too. So a smart pointer to an `int`
does not refer, with its count in a member that releases it or not, and
`std::unique_ptr<std::string_view>` does.

An owner with a unary `*`, or else a `[]`, and no `begin`, that holds what
they refer to elsewhere than in itself, is a *handle*: a smart pointer, and
not `std::optional`, whose object is one of its members. It owns one object
or array elsewhere: moving it transfers that, so `move p` does not
invalidate `p.get()`, and neither does a change that only moves handles or
points them elsewhere (Cpp1 calls), as growing a
`std::vector<std::unique_ptr<T>>`, which moves its elements, inserting
into the middle of one (a rule says so, since the body move-assigns into an
element it moved from, which its summary does not know is null), or
`u.swap(w)`. A change that may end what they own, as `pop_back`, `erase`,
`reset` or assigning one a new pointer, invalidates it.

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
bad.cpp2:7:18: error: p refers into v, which 'v.push_back(4)' on line 6 may invalidate - take p again after the change, or copy what it refers to before it [invalidated-view]
bad.cpp2:11:18: error: sv refers into s, which 's = "other"' on line 10 may invalidate - take sv again after the change, or copy what it refers to before it [invalidated-view]
bad.cpp2:14:18: error: it refers into v, which 'grow(v)' on line 13 may invalidate - take it again after the change, or copy what it refers to before it [invalidated-view]
bad.cpp2:15:20: error: 'v.push_back(e)' changes v, the range of the enclosing for loop over v, which invalidates its iteration - change v after the loop, or loop over its indexes [range-invalidated]
bad.cpp2:18:18: error: q refers into v, which 'v.clear()' on line 17 may invalidate, on some path to here - take q again after the change, or copy what it refers to before it [maybe-invalidated-view]
```

Accepted: element assignment, an erase loop that takes `erase`'s result,
and, under the default rules, a map's insertion:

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

## Severity

A report is an error when it rests on the rules above: a scope's end, a
move, a marking, a borrow rule, a change or a store that a body shows
by the rules of body summaries, as one into a namespace-scope object, a
throw out of the function, or what a coroutine's frame keeps. It is a warning when it rests on an
assumption about code the check cannot read:

- the change is assumed of a call that runs no body known here: a callee
  without a body, a call through a function pointer, a recursive call, a
  virtual call that may run an override, or a call deeper than 24 bodies,
  also inside the bodies of the callees it does read (body summaries); or
- every borrow it ends was only assumed of a call's result, of a call
  that runs no body known here (What a call's result refers into); or
- every borrow it ends was only assumed stored by a call that runs no
  body known here: a borrow of what each argument of a reference, pointer
  or referring class parameter binds or refers to, into what each other
  argument it may change (a non-const lvalue reference or pointer to a
  type that refers) or its non-const object holds, when the first's type
  can reach an object of a type the second may refer to, so
  `link(a, c)` of a `void link(node& a, node& b)` keeps a borrow of `c`
  in `a`, but `count(v, x)` of a `void count(std::vector<int>& v, int& x)`
  keeps none; not for a constructor, or a function marked
  `cpp2::stores("none")` or with a parameter marked
  `clang::lifetime_capture_by`, whose markings say what it stores; or
- every borrow it ends was only assumed kept by a constructor whose body
  is not known here, or stores elsewhere than into its object: each
  argument it takes by non-const reference or pointer, and each one it
  takes by reference whose type can reach an object of a type the class
  refers to, as a call's may, so a `file(const std::string& path)` with an
  `impl*` member keeps no borrow of `path`; or, for a class not marked
  `gsl::Pointer`, what the one value it is made from refers into or, for an
  owner, the owner's elements, unless it takes it by a reference it may not
  keep, other than a `std::function`,
  `std::move_only_function`, `std::copyable_function` or `std::any`, which
  holds a copy of that value (Borrows held by other objects). A copy of
  such an object keeps the assumption.

Of the changes that reach a use, one shown by a rule or a body is reported
over an assumed one, whichever comes first on a path and on whichever path
into a join, so a use that some path reaches after a shown change is an
error. `escaping-borrow` and `owned-borrow` are warnings when the borrow
they name was only assumed kept, and so are `dangling-view` and
`exclusivity-violation` when the result they follow was only assumed to
refer into an operand. Each warning says what it assumed and the fix: mark
the callee `gsl::lifetime_const` or give it a borrow rule; define the
function where it is seen, or mark it `cpp2::result("none")` or what it
returns into `clang::lifetimebound`, or `cpp2::stores("none")` or what it
stores `clang::lifetime_capture_by`; or define the constructor where it is
seen, take its parameter by value, or mark the class
`gsl::Pointer`.

## Assumptions

The check trusts that:

- nothing writes through a `const_cast`, and no `reinterpret_cast` or
  other cast rereads memory as another type: a pointer converted to point
  to another type, as `unchecked_cast<*T>(storage.data())`, points to an
  object placed in that storage, which the storage's scope or owner does
  not end;
- pointer arithmetic stays within its element, never reaching a
  neighbouring element or field;
- markings and borrow rules files are true;
- a function with no visible body changes everything it is given by
  non-const reference or pointer, its result refers into its object and
  every reference, pointer and borrow argument, and it stores a borrow of
  each such argument into each other one it may change (a report resting
  on any of these is a warning, Severity);
- `const` is trusted only where there is no body to read: a const member
  function with no visible body changes nothing but its object's
  `mutable` members that are or hold an owner, and one with a body changes
  what its body does;
- a pointer or reference member may point anywhere, its own
  object's members included, so a structural change through it, as
  `p->push_back(x)`, is a change of all the object owns and holds; a
  pointer held by a `gsl::Owner` points into what the owner owns, as
  P1179 takes;
- an object constructed by a constructor whose body is known holds what
  that body stores into it, in Cpp2 code and in a Cpp1 body alike; one
  whose body is not known may keep each argument it takes by non-const
  reference or by pointer, and by reference when its type can reach what
  the class refers to (a report resting on it is a warning, Severity), and one it takes by value
  is not changed through the object;
- different decimal integer literal indexes, `v[0]` and `v[1]`, name
  different elements, unless the `operator[]` is marked
  `cpp2::aliasing_index`; `exclusivity` takes the same rule.

## Limits

- A borrow follows member paths at each level, `p*.a` apart from `p*.b`,
  and elements subscripted by a decimal integer literal: a borrow of
  `grid[1][0]` stays valid across `grid[0].push_back(x)`. Any other
  subscript, `grid[i]`, one through an `operator[]` marked
  `cpp2::aliasing_index`, and an element reached otherwise, as by
  `front()` or iteration, may be any element, so `grid[i].push_back(x)`
  invalidates it, as does a change to `grid` itself.
- A change that removes elements, as `erase`, `pop_back` or `resize` to
  fewer, invalidates the borrows of every element of the owner, also of
  those the standard keeps valid, as a `std::vector`'s elements before the
  position erased: a borrow records no position for a call to compare
  with, and the rules file has no marking for "keeps the elements before
  this position". So `p := v[0]&; _ = v.erase(v.end() - 1); p*` is
  reported; take the borrow again after the change.
  [escaping-store](escaping-store.md) takes the same change the other way,
  as taking away every store into the owner, so `views.push_back(s);
  views.pop_back();` with another element removed is not reported. Each
  check takes the direction whose wrong answer has a cheap way out: a
  borrow wrongly reported here is fixed by taking it again after the
  change, whereas a store wrongly reported there, as by code that pushes a
  view onto a stack and pops it before returning, would have no fix.
- A borrow stored into an object that is not a local (a namespace-scope
  object, an object reached through a pointer the function was not
  given) is not followed. `escaping-store` reports a store of a borrow
  that ends with the function into a namespace-scope or `static` object,
  but not one that a Cpp2 body makes into an object declared in Cpp1. A holder's borrows are one set for all its
  parts, and so are those of `this`'s pointer members in its methods, of
  a closure called away from where it was made and of a local holder in a
  Cpp1 body: a change through `a*` invalidates a borrow of `b*`'s
  elements too.
- A borrow constructed from an owner by a constructor whose body is not
  known here, or that stores elsewhere than into its members and what
  they own, is taken to view the owner's elements, as `std::span` does.
- A coroutine's result stored into a container, `gens.push_back(chars(s))`,
  is not followed.
- A Cpp1 body is followed through its pointers and references only: a
  view it makes, as `std::string_view(s)` stored into a namespace-scope
  container, and what a parameter taken by value refers into are not
  followed.
- Views that an algorithm copies from one container into another are not
  followed: `std::copy` or `std::ranges::transform` into a
  `std::back_inserter(k)`, or into `k.begin()`. A copy that the container
  makes, `k = w`, `k.assign(b, e)` or `std::vector(b, e)`, is.
- A thrown value is checked against the innermost `try` block only: a
  borrow of a local of an outer `try` block thrown from an inner one that
  does not catch it, a rethrow `throw;`, a throw from a function
  expression called elsewhere, and `std::make_exception_ptr` or
  `std::throw_with_nested` are not checked.
- A borrow returned from a function borrows what the function's summary
  says on any path, not per path.

## Diagnostics

- `invalidated-view`: `p refers into v, which 'v.push_back(4)' on line 6
  may invalidate`, or `... declared on line N, whose scope has ended`, or
  `... which 'move v' on line N moves from`.
  The object named is the local the borrow refers into, or the part of it
  that the change names, `c.d`, also when the
  change reaches it through another name: `e refers into v, which
  'pp**.push_back(3)' on line 9 may invalidate`. For a coroutine's result,
  `k refers into s, which 's = "y"' on line 8 changes - the coroutine that
  made k reads s when it runs: take that parameter by value, or do not
  change s while k lives`.
- `maybe-invalidated-view`: the same, `on some path to here`; or `s may
  refer into v, which ...` when the borrow may refer into another object
  that did not change.
- `range-invalidated`: `'v.push_back(e)' changes v, the range of the
  enclosing for loop over v, which invalidates its iteration`; for a
  change on some path only, or of an object that only may be the range,
  `may change`. For a coroutine,
  `'s.push_back(c)' changes s, which the coroutine of the enclosing for
  loop over chars(s) reads - take that parameter of the coroutine by value,
  or change s after the loop`.
- `dangling-view`: a borrow stored past its full-expression that refers
  into a temporary of it (LANGUAGE.md, Lifetimes).
- `view-capture`, a warning with `-view-capture-warnings` only: `this
  capture copies the view 'name' but not what it refers to, which the caller
  must keep as long as the function expression - write 'to_owned(name)$' to
  capture a copy of that`, for a by-value capture of a parameter's
  `std::string_view` or `std::span` by a function expression that the
  function returns or stores where it outlives the function.

The change is spelled as written. Each message ends with what to do:
`- take p again after the change, or copy what it refers to before it`,
`- copy what p refers to before the move`, `- declare v in a scope that
holds the use of p`, or for a loop `- change v after the loop, or loop
over its indexes`. A change that no body known here makes, but that the
check assumes, is a warning (Severity) that says why and how to say
otherwise: `- 'widget::refresh' may run an override, so it is assumed to
change w; if it does not, mark it 'gsl::lifetime_const' or give it a
borrow rule`, or `- the body of 'audit' or of a function it calls is not
known here, ...`. One of a borrow assumed kept adds to its fix `; o is
only assumed to keep v: the constructor that made it is not known here,
stores elsewhere than into its object, or makes a class not marked
'gsl::Pointer' - define the constructor where it is seen, take that
parameter by value if it does not keep it, or mark the class
'gsl::Pointer' if it does`.
- `owned-borrow`: `'std::unique_ptr' takes ownership of what x& points
  to, in x, whose scope or owner ends it too - give it only a pointer that
  nothing else owns, as 'release()' returns`, or `'std::destroy_at' ends
  the lifetime of what s& points to, ...`, for a pointer known to refer
  into an object of the program, at a parameter marked
  `cpp2::takes_ownership`, other than to an object placed in its storage
  (Assumptions), as `std::destroy_at` of a `T` constructed in an array of
  `std::max_align_t` takes. A local pointer given to such a
  function refers into the owner it makes or changes afterwards, and one
  given to a function that makes no owner, as `std::free(p)`, points to no
  object: a later use is `invalidated-view`, `p points to what
  'std::free(p)' on line 4 ended - give p a new value before this use`.
- `escaping-borrow`: `the returned reference refers into x, which ends with
  the function - return a value, as '-> T'` for the result `p*` of a
  `-> forward T` or `-> forward _` function where `p` was assigned `x&`, and `the returned
  value refers into x, which ends with
  the function - return a copy of what it refers to` for a returned value
  of a type that may refer, or a function expression, that refers into a
  local or a parameter taken by value, other than into what it owns
  through a smart pointer, which may be moved or shared out. A value
  thrown outside every `try` block of the function leaves it as a returned
  one does: `the thrown value refers into x, which ends with the function -
  throw a copy of what it refers to`, as for `throw(x&)` or
  `throw(std::string_view(s))`. One thrown inside a `try` block that
  refers into a local declared in that innermost `try` block reaches its
  handlers after the local ends: `the thrown value refers into y, declared
  in the enclosing try block, which ends before its handlers run - ...`.
  Another throw inside a `try` block is not checked, since a handler of
  the function may catch it while the local lives. When the
  borrow is one a function expression's capture of an address holds, as
  that of `x&$` in a closure returned or held by a returned container, the
  message adds `, or capture one ('x$' rather than 'x&$')`. Unless
  `-no-escaping-store`, `this stores a borrow of x in v, which
  outlives the function, while x ends with it - ...` is reported for such
  a borrow stored into what outlives the function, and still there when it
  returns: the object, a namespace-scope, `static` or named return object,
  or what an `out` or reference parameter of the function names
  ([escaping-store.md](escaping-store.md)). A returned closure or a store
  that the syntactic `dangling-capture` reports stops the typed checks
  first.
- `invalid-borrow-rules`: `file:line: message` for a rules file.
