# Building and using cppfrontier

CMake looks for Clang and LLVM 21 in `/usr/lib/llvm-21`, or in the prefix given
as `-DCPPFRONTIER_LLVM_ROOT=...`, and stops if the LLVM it finds is not 21.
Clang compiles against the system's libstdc++, its default on Linux. CMake
fetches lexy and Catch2. [docs/TESTING.md](TESTING.md) describes the
tests and the sanitizer and debug builds.

The build produces `build/cppfrontier`, which takes upstream cppfront's flags
(`cppfrontier -help`; `stdout` as the path of `-output`, `-source-map` or `-MF`
writes to the stream), and `build/cppfrontier-lsp`, a Language Server Protocol
server on standard input and output, whose diagnostics, definitions, hover,
references, rename, completion and signature help come from the translator and
Clang; its `initialize` request's
`initializationOptions: {"flags": ["-checked-arithmetic", ...]}` takes the
command line's flags that set the checks and what the translation accepts. `-experiment=list` lists
the opt-in language experiments.

Each translation is compiled by Clang 21 in process, one Clang instance per
file on the `-j` workers. Clang loads the runtime (`runtime/cpp2util.h`)
precompiled for the file's standard and standard library mode
(`build/clang-pch/`), which the build makes for `c++20`, `c++23` and `c++26`,
each without and with `CPP2_INCLUDE_STD` or `CPP2_IMPORT_STD`; a runtime
header changed since then is reported, and `cmake --build build` precompiles
it again. Each `.h2` header that an input includes is translated in memory in
place of its `.h` file. Clang's diagnostics come back as Cpp2 diagnostics:
each about Cpp2 code is placed on the token it is about, spells types in Cpp2, carries a
code from `docs/DIAGNOSTICS.md`, and has no notes from inside the runtime.
The typed checks then read the types and callees Clang found.

- By default, Clang only checks the file (`-fsyntax-only`), and its `.cpp`
  is written only when neither the translator nor Clang reports an error.
- `-c` writes an object file for each input (`x.o`, or the `-output` path
  for one input), and `-exe path` links all inputs into one executable
  through the `clang++-21` driver. `-g` adds debug information whose line
  table names the Cpp2 lines, and `-O`, `-O1`, `-O2`, `-O3`, `-Os`, `-Oz` or
  `-Og` sets the optimization level (default `-O0`). `-library-hardening`
  turns on the standard library's precondition checks
  (LANGUAGE.md, Safety checks).
- `-translate-only` writes the `.cpp` without Clang, as upstream cppfront
  does, so the typed checks do not run; another C++ compiler reports what it
  can. It is the fast mode for iterating on the translator (Clang adds about
  0.1 s per file), and the tests that compare translated text and the
  scripts that compile with g++ use it.
- `-std=c++20`, `c++23` (the default) or `c++26` selects the standard.

```sh
cppfrontier hello.cpp2                       # hello.cpp, checked by Clang
cppfrontier -translate-only hello.cpp2       # hello.cpp, translated only
cppfrontier -exe hello -O2 hello.cpp2 && ./hello
cppfrontier -c -g -std=c++26 a.cpp2 b.cpp2   # a.o and b.o
```

## Warnings

A warning ends with its code, `[copied-last-use]`, and does not stop the
translation. `-Werror` makes every warning an error, and `-Werror=code`,
repeatable, the ones with that code:

```sh
cppfrontier -Werror=copied-last-use -Werror=use-after-maybe-move app.cpp2
```

[DIAGNOSTICS.md](DIAGNOSTICS.md) lists the codes. `-no-copied-last-use`,
`-no-use-after-move` and the other flags that `cppfrontier -help` lists turn a
check off.

## The runtime

Generated code includes the headers in `runtime/`: upstream's runtime with the
patches listed in `runtime/README.md`, under upstream's license
(`runtime/LICENSE`).
