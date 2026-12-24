# Hand-ported programs

Programs written in Cpp2 from Cpp1 tutorials, reference examples and tricky
compiler cases. Each was written from the Cpp2 documentation, so it also checks
that the documentation is enough to write correct code.

- `<topic>/<name>.cpp2` with `<name>.out`: translated and compiled in process
  by the translator's Clang (`-exe`) with `-std=c++23` (or `// cxx-std: c++26`),
  run, and compared with the `.out` file,
  trailing newlines included. The program must exit 0, or with the status a
  `// exit: N` line gives.
- `<topic>/<name>.cpp2` with `// expect-error: text` lines: must be rejected,
  by the translator or by Clang's check of its translation, with each text in
  the diagnostic lines (not the status line).
- The `ports-gcc` label runs each port again translated with
  `-translate-only` and compiled by g++ with `-Werror=narrowing`
  (`tools/run-port.sh --cxx`). There, a `.h2` header in a port's directory or
  below that it includes (`#include "x.h2"`), or that such a header includes,
  is translated with the port's flags before the port is compiled; one
  outside that directory is an error.
- `// errors-from: clang` marks expected errors that only the in-process
  Clang check reports (the typed checks of `docs/ARCHITECTURE.md`); the
  `ports-gcc` run requires the port to translate without them.
- `// decided-by: clang` marks a program that compiles only as Clang's
  decision round lowers it (`docs/TYPE_INFORMATION.md`, Moves); the
  `ports-gcc` run requires it to translate, and does not compile it.
- `// link: x.tu.cpp2` names another translation unit by its path from the
  port's directory, which is translated with the port's flags, with the
  headers it includes, and linked into the program. A `.tu.cpp2` file is not
  a port of its own.
- An include directory flag, `// flags: -I x_files/include`, names a
  directory relative to the port's; the headers found through it are
  translated too, and the compiler searches them (`programs/ray_caster.cpp2`).
- `// flags: ...` adds translator flags; `-fno-exceptions` and `-fno-rtti`,
  also abbreviated, are also passed to the compiler. Each of `flags`, `cxx-std` and `exit`
  may appear once. `experiments/` holds the ports of
  opt-in experiments, each with `// flags: -experiment=name`
  (`docs/EXPERIMENTS.md`); `<name>_default.cpp2` is the program without
  the flag, changed only where the default requires, showing the default
  behavior.

`upstream/` holds small programs that show one difference from upstream cppfront
each (`docs/UPSTREAM_DIFFERENCES.md`). The header says what each translator does
in a `// cppfrontier:` and an `// upstream:` comment, and states upstream's
result, which `tools/upstream-ports.sh` checks by running upstream on the program,
in `// upstream-output:`, `// upstream-error:`, `// upstream-cpp1-error:` or
`// upstream-failure:` lines (the script's header describes them). Ports in the
other directories may have these lines too. The script builds upstream from
`../cppfront`; run it after changing such a port or updating upstream.

`highlights/` holds the examples of the pages in `docs/highlights/`; change both
together.

A comment at the top of each file gives its source and what it exercises, and
any difference from upstream cppfront. Run them with `ctest -L '^ports$'`,
and the g++ run with `ctest -L ports-gcc`.
