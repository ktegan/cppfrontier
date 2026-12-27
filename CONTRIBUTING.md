# Contributing

cppfrontier is a place to try ideas for Cpp2, so an experiment that does not
work out is as useful as one that does.

## Reporting a bug

Please include a small `.cpp2` program, the command line, and what you expected.
If cppfront treats the program differently, look first in
[docs/UPSTREAM_DIFFERENCES.md](docs/UPSTREAM_DIFFERENCES.md), which lists the
deliberate differences.

## Making a change

1. Read [docs/HOW_IT_WORKS.md](docs/HOW_IT_WORKS.md) to find the stage to change.
2. For a new language idea, add an experiment
   ([docs/EXPERIMENTS.md](docs/EXPERIMENTS.md#adding-one)): it is off by default
   and easy to remove. Changes to the default language follow the
   [design principles](#design-principles).
3. Add a small program with its expected output or errors to `tests/ports/`
   ([tests/ports/README.md](tests/ports/README.md)). Most behavior is tested this
   way; `tests/unit/` tests single stages.
4. Update the page that states the rule: [docs/LANGUAGE.md](docs/LANGUAGE.md) or
   the experiment's own page.
5. Run the tests ([docs/TESTING.md](docs/TESTING.md)).

Code is C++20. Outside tests, give integers and strings that carry meaning a named
`constexpr` constant that says what they are for. Contributions are under the project's MIT License, and changes to
the headers in `runtime/` under theirs (`runtime/LICENSE`).

## Design principles

cppfrontier is meant to be a clean reference implementation of Cpp2 that is
easy to understand, modify and extend, fairly performant and useful, and
mostly a testbed for experiments. Where the Cpp2 documentation leaves a rule
open, the rule is chosen by these criteria, in order:

0. an option that is clearly superior;
1. the simplest and most consistent rule, one that applies the same way to
   every input;
2. what Cpp2 and upstream cppfront do;
3. the more ergonomic for the user;
4. the more consistent with Cpp1.

Types come from Clang: the typed checks read the types, callees and
declarations that the in-process Clang compile gives each Cpp2 expression.
Lowering runs before Clang, so it reads only the declared types of names
declared in Cpp2 in the translation unit and a list of standard library
types; a lowering rule that depends on another type is left to the Cpp1
compiler, through a `static_assert` or trait in the generated Cpp1, or
applied only where the type is visible
([docs/TYPE_INFORMATION.md](docs/TYPE_INFORMATION.md)). A check that
only reports earlier what the Cpp1 compiler already reports clearly is not
added.
