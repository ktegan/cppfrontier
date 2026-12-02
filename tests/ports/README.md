# Hand-ported programs

Programs written in Cpp2 from Cpp1 tutorials, reference examples and tricky
compiler cases. Each was written from the Cpp2 documentation, so it also checks
that the documentation is enough to write correct code.

- `<topic>/<name>.cpp2` with `<name>.out`: translated, compiled with
  `-std=c++23` (or `// cxx-std: c++26`) and `-Werror=narrowing`, run, and compared with the `.out` file,
  trailing newlines included. The program must exit 0, or with the status a
  `// exit: N` line gives.
- `<topic>/<name>.cpp2` with `// expect-error: text` lines: must be rejected,
  with each text in the diagnostic lines (not the status line).
- A `.h2` header beside a port that it includes (`#include "x.h2"`), or
  that such a header includes, is translated with the port's flags before
  the port is compiled.
- `// link: x.tu.cpp2` names another translation unit beside the port, which
  is translated with the port's flags, with the headers it includes, and
  linked into the program. A `.tu.cpp2` file is not a port of its own.
- `// flags: ...` adds translator flags; `-fno-exceptions` and `-fno-rtti`,
  also abbreviated, are also passed to the compiler. Each of `flags`, `cxx-std` and `exit`
  may appear once. `experiments/` holds the ports of
  opt-in experiments, each with `// flags: -experiment=name`
  (`docs/EXPERIMENTS.md`); `<name>_default.cpp2` is the program without
  the flag, changed only where the default requires, showing the default
  behavior.

A comment at the top of each file gives its source and what it exercises, and
any difference from upstream cppfront. Run them with `ctest -L ports`.
