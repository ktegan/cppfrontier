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
   [design principles](README.md#design-principles).
3. Add a small program with its expected output or errors to `tests/ports/`
   ([tests/ports/README.md](tests/ports/README.md)). Most behavior is tested this
   way; `tests/unit/` tests single stages.
4. Update the page that states the rule: [docs/LANGUAGE.md](docs/LANGUAGE.md) or
   the experiment's own page.
5. Run the tests ([docs/TESTING.md](docs/TESTING.md)).

Code is C++20. Contributions are under the project's MIT License, and changes to
the headers in `runtime/` under theirs (`runtime/LICENSE`).
