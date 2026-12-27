# `delegate`

Enable with `-experiment=delegate`.
Explores: a new feature.

## What it enables

`@delegate<member>` on a type generates a forwarding function for each
public function of the data member's type: same name, template
parameters, parameters and return form, with a body that calls
`this.member.f(args...)`. Functions with an `in` or `inout` `this` are
forwarded. Operators and special member functions are not.

A function the type declares itself is kept, so the type can override what
it delegates. `@delegate<member, f, g>` forwards only `f` and `g`. A type can
have several `@delegate`s for different members.

## Why it is useful

Composition is often preferred to inheritance. The cost is boilerplate: a
type that wraps another and wants to expose most of its interface needs one
hand-written forwarding function per function, and the list has to be
kept up to date as the wrapped type changes. `@delegate` generates that list
and keeps it in step. Unlike public inheritance, the wrapper does not
convert to the member's type, and it can replace any forwarded function
with its own.

The generated functions are ordinary IR members of the type, so later
stages treat them like written ones and they appear in the lowered Cpp1.

The limits: the member's type must be a non-template type declared in this
translation unit, and not nested in another template, since the translator has no Cpp1 type information. A
`std::vector` member cannot be delegated to.

## Prior art

- **Kotlin's class delegation**, `class Derived(b: Base) : Base by b`,
  generates forwarding methods for an interface, and methods the class
  overrides are kept. Kotlin delegates an interface. `@delegate` delegates
  every public function of a concrete type, or a named subset.
- **Go's struct embedding** promotes the methods of an embedded field to
  the outer struct, and the outer struct's own methods take precedence. Go
  reports an ambiguous name only where it is used. `@delegate` reports it
  at the type, as `delegate-ambiguous`.
- **Rust** has no built-in form. Crates such as `delegate` generate the
  forwarding methods with macros, naming each one.
- **Metafunctions** (Herb Sutter, P0707) generate members from a type's
  declaration. `@delegate` is one, applied to the type of a data member.

## Example

```cpp
#include <map>

Inventory: type = {
    items: std::map<std::string, int> = ();
    operator=: (out this) = { }
    add: (inout this, name: std::string, n: int) = { items[name] += n; }
    count: (this, name: std::string) -> int = {
        it := items.find(name);
        if it == items.end() { return 0; }
        return it*.second;
    }
    kinds: (this) -> std::size_t = items.size();
}

// An inventory that also prints every change.
AuditedInventory: @delegate<inventory> type = {
    inventory: Inventory = ();
    operator=: (out this) = { }
    add: (inout this, name: std::string, n: int) = {
        std::cout << "add " << n << " " << name << "\n";
        inventory.add(name, n);
    }
}

main: () = {
    stock: AuditedInventory = ();
    stock.add("bolt", 40);
    stock.add("nut", 25);
    stock.add("bolt", 10);
    std::cout << stock.count("bolt") << " bolts, " << stock.kinds() << " kinds\n";
}
```

`add` is the type's own. `count` and `kinds` are generated:

```cpp
[[nodiscard]] auto AuditedInventory::count(cpp2::impl::in<std::string> name) const& -> int  {
    return (*this).inventory.count(name);
}

[[nodiscard]] auto AuditedInventory::kinds() const& -> std::size_t  {
    return (*this).inventory.kinds();
}
```

Output:

```
add 40 bolt
add 25 nut
add 10 bolt
50 bolts, 2 kinds
```

Rejected:

```cpp
Engine: type = { start: (inout this) = { } stop: (inout this) = { } }
Radio: type = { start: (inout this) = { } tune: (inout this, f: double) = { } }
Car: @delegate<engine> @delegate<radio> type = {
    engine: Engine = ();
    radio: Radio = ();
}
Playlist: @delegate<songs> type = { songs: std::vector<std::string> = (); }
```
```
dbad.cpp2:3:1: error: 'start' is forwarded by more than one @delegate of 'Car' [delegate-ambiguous]
dbad.cpp2:7:1: error: the type 'std::vector<std::string>' of 'songs' is not declared in this translation unit [delegate-unknown-type]
```

`@delegate<radio, tune>` resolves the first error, and so does a `start`
that `Car` declares itself.

## Rules and diagnostics

### Accepted form

```
delegate-metafunction:
    '@delegate' '<' identifier '>'
    '@delegate' '<' identifier ( ',' identifier )+ '>'
```

The first identifier names a data member of the type, not a base (`this`),
whose type is a Cpp2 type of this translation unit, looked up in the type,
then in each enclosing namespace outward, or an alias or using-declaration
of one, followed from where the alias or using-declaration is declared; a
namespace alias in a qualified name stands for the namespace it names, and a
name not declared in a namespace is looked up in the namespaces its
using-directives name and in its anonymous namespaces.
Any others name functions of the member's type.

- Forwarded: each public function of the member's type and of its bases
  that are non-template Cpp2 types of this translation unit, transitively,
  whose `this` is `in` or `inout`, except operators, special member
  functions and the implementation functions metafunctions generate with a
  `cpp2_` name, as an `@adt`'s `cpp2_adt_value`, which would make the
  delegating type look like the member's to `is` and `as`. A function of a
  type hides its bases' functions of that name. The forwarding
  function has the same template parameters, parameters, `this` passing and
  return form, and calls `this.member.f<Ts>(args...)`, naming an unnamed
  parameter or template parameter (`_`) as Cpp1 names it. A parameter's
  default argument is not copied, since it may name what only the member's
  type can access: a function with trailing defaults forwards as one
  function for each number of arguments it may be called with, each passing
  those. An expression body
  forwards as an expression body, so a deduced return type is deduced the
  same way.
- A name in a parameter type, the return type, a template
  parameter or the `requires` clause that names a declaration of the member
  type's scopes, file scope included, a type, namespace, alias, object,
  function or concept, is qualified from the global namespace, as in
  `::lib::Counter::Kind`, `::lib::Counter::start` or `::Kind`, so that a
  member of the delegating type does not hide it, a template by its template parameters, as in
  `::Stack<T>::Store::Size`, and so is one that a using-declaration in such a
  scope declares, or that a
  using-directive there brings from a namespace declared beside it,
  `::lib::Unit` for `using detail::Unit;` in `lib`. An anonymous namespace,
  which has no name, is left out, as in `::lib::Amount` for an `Amount` in
  `lib`'s anonymous namespace. The function's own
  parameters and template parameters hide those names, as do the template
  parameters of the templates enclosing the member type. A
  function with a named return list returns the member type's `f_ret`:
  `minmax: (this, v: std::vector<int>) -> (lo: int, hi: int)` forwards as
  `auto Wrapper::minmax(...) const& -> ::Stats::minmax_ret`, and a function
  template's takes its template arguments, `::Stats::pick_ret<T>`.
- Not forwarded: a name the type already declares, or that another of its
  metafunctions generates, as `@hashable`'s `hash`, before or after the
  `@delegate`. The check is by name, so one declaration hides every
  overload of that name.
- The member's type is found by name lookup from the type: a nested type,
  a namespaced type, in any declaration of a reopened namespace, or one
  declared later in the file. Its metafunctions are applied first, so the
  functions they generate, such as an `@adt`'s `is_Case()` or another
  `@delegate`'s forwarding functions, are forwarded wherever it is declared.
- `delegate-unknown-member`: no member is named, or the type has no data
  member of that name.
- `delegate-unknown-type`: the member's type is not declared in this
  translation unit, or is a trait's `dyn_` type, which the
  [`trait`](trait.md) experiment generates after the metafunctions run.
- `delegate-template-type`: the member's type is a template, or is nested
  in a template that does not enclose the type.
- `delegate-enclosing-type`: the member's type encloses the type, whose
  members its metafunctions would change.
- `delegate-unknown-function`: a selected name is not a function of the
  member's type.
- `delegate-not-forwardable`: a selected function cannot be forwarded,
  such as a static or private one.
- `empty-metaclass-argument`: the argument list has an empty entry, as in
  `@delegate<m, , f>`.
- `delegate-ambiguous`: two `@delegate`s would forward the same name.

Full entry: [`EXPERIMENTS.md`](../EXPERIMENTS.md#current-experiments).

Tests:
[`delegate.cpp2`](../../tests/ports/experiments/delegate.cpp2),
[`delegate_forms.cpp2`](../../tests/ports/experiments/delegate_forms.cpp2),
[`delegate_signature_names.cpp2`](../../tests/ports/experiments/delegate_signature_names.cpp2),
[`delegate_generated_functions.cpp2`](../../tests/ports/experiments/delegate_generated_functions.cpp2),
[`delegate_enclosing_namespaces.cpp2`](../../tests/ports/experiments/delegate_enclosing_namespaces.cpp2),
[`delegate_template_scope.cpp2`](../../tests/ports/experiments/delegate_template_scope.cpp2),
[`delegate_file_scope_names.cpp2`](../../tests/ports/experiments/delegate_file_scope_names.cpp2),
[`delegate_chain.cpp2`](../../tests/ports/experiments/delegate_chain.cpp2),
[`delegate_error.cpp2`](../../tests/ports/experiments/delegate_error.cpp2),
[`delegate_nested_in_template_error.cpp2`](../../tests/ports/experiments/delegate_nested_in_template_error.cpp2),
[`trait_delegate_error.cpp2`](../../tests/ports/experiments/trait_delegate_error.cpp2),
[`experiment_delegate_test.cpp`](../../tests/unit/experiment_delegate_test.cpp).
