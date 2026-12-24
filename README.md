# cppfrontier

cppfrontier is a Cpp2 compiler based on Herb Sutter's
[cppfront](https://github.com/hsutter/cppfront). It uses Clang to get exact C++
types and can output `.cpp` files or, through LLVM, executables.

## Highlights

What cppfrontier adds to Cpp2 and cppfront. Each page has a short example you
can run.

- **[Dangling references are compile errors](docs/highlights/memory-safety.md).**
  Using a pointer, view or iterator after its container has changed is
  reported, by default and without annotations.
- **[Sum types and pattern matching](docs/highlights/pattern-matching.md).**
  Declare a type's cases in one line each, take them apart by pattern, and get
  an error for a case you forgot.
- **[Traits](docs/highlights/traits.md)** (experiment). Rust-style traits for
  shared behavior, generic code checked where it is written, and run-time
  interfaces, also for types you did not write.
- **[One command, and errors about your code](docs/highlights/tools.md).** Clang
  is built in: compile to an executable in one step, read errors in terms of
  Cpp2, debug Cpp2 lines, and use a language server in your editor.
- **[A place to try language ideas](docs/highlights/experiments.md).** Fifteen
  opt-in experiments, among them `?`, `defer` and linear types, and a
  short path to adding your own.

[How it works](docs/HOW_IT_WORKS.md) is a brief tour of the design: the
stages, and how Clang tells us what the Cpp2 source cannot.

## Goals

- **A reference implementation that is easy to understand, modify, and
  extend.** Each pipeline stage has one clear input and output, semantic
  transforms are independent of the CLI and editor adapters, and data flow is
  explicit rather than global.
- **A testbed for experiments.** The main use is trying possible new Cpp2
  features or changes to existing ones. Code should be structured so that an
  experiment touches as few stages as possible and is easy to remove.
- **Full Cpp2 compatibility.** The default behavior follows the Cpp2
  language documentation, and the whole upstream regression corpus is part of
  the test suite. Matching upstream cppfront exactly is not a goal: where the
  documentation leaves a rule open, it is chosen by the
  [design principles](#design-principles) and stated in
  [docs/LANGUAGE.md](docs/LANGUAGE.md). Choices that differ from upstream are
  listed in [docs/UPSTREAM_DIFFERENCES.md](docs/UPSTREAM_DIFFERENCES.md).
  Experimental changes are opt-in, so they never change the default
  language; see [docs/EXPERIMENTS.md](docs/EXPERIMENTS.md).
- **Fairly performant and useful.** The command line accepts upstream's
  flags, so `cppfrontier` can stand in for `cppfront` in a build. It also has a
  language server (`cppfrontier-lsp`) and source maps. Translation alone
  (`-translate-only`) should stay within a small factor of upstream's speed.

Generated Cpp1 is meant to have upstream's semantics. It does not have to
match upstream byte for byte.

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

## Building and testing

cppfrontier needs Clang and LLVM 21 with their development files: on Debian
and Ubuntu, `clang-21`, `libclang-21-dev` and `llvm-21-dev` (from
[apt.llvm.org](https://apt.llvm.org) where the distribution lacks them).
CMake looks for them in `/usr/lib/llvm-21`, or in the prefix given as
`-DCPPFRONTIER_LLVM_ROOT=...`, and stops if the LLVM it finds is not 21.
Clang compiles against the system's libstdc++, its default on Linux. The
tests compare against upstream cppfront, so check it out next to this
repository, at `../cppfront` (the audit used commit `66eb614`). CMake fetches
lexy and Catch2.

```sh
cmake -B build -G Ninja             # -DCPPFRONTIER_LLVM_ROOT=/opt/llvm-21 for another prefix
cmake --build build
(cd build && ctest -j6)             # everything; needs g++
(cd build && ctest -j6 -LE corpus)  # all but the corpus checks
(cd build && ctest -j6 -L '^ports$') # the ports, in process
./build/cppfrontier-tests "[cli]"   # one tag: [cli], [lsp], [source-map], ...
```

The build produces `build/cppfrontier`, which takes upstream cppfront's flags
(`cppfrontier -help`; `stdout` as the path of `-output`, `-source-map` or `-MF`
writes to the stream), and `build/cppfrontier-lsp`, a Language Server Protocol
server on standard input and output, whose diagnostics, definitions, hover,
references, rename, completion and signature help come from the translator and
Clang; its `initialize` request's
`initializationOptions: {"flags": ["-checked-arithmetic", ...]}` takes the
command line's flags that set the checks. `-experiment=list` lists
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

The `ports` label runs the programs in `tests/ports/` (its `README.md`),
compiled in process (`tools/run-port.sh`), except those Clang is known to
fail (`tools/strict-compile.sh`'s `KNOWN` list), whose tests are disabled.
The `ports-gcc` label runs each port translated with `-translate-only` and
compiled by g++, the oracle that tells a Clang-only failure from a
translation bug (`-DCPPFRONTIER_GCC_PORTS=OFF` drops it), and
`-DCPPFRONTIER_CLANG_PORTS=ON` adds the same with clang++ (`ports-clang`).

The `corpus` label runs the `tools/` scripts, each of which fails on any
regression; those that compile the Cpp1 with g++ translate with
`-translate-only`:

- `corpus-pure2.sh` and `corpus-mixed.sh`: every upstream regression test
  translates, compiles and prints upstream's output, and every `*-error` test
  is rejected, except the deliberate differences that `CMakeLists.txt` and
  `tests/corpus/` list.
- `diagnostics-parity.sh`: every `*-error` test is rejected with an error on
  each line upstream reports one.
- `runtime-patches.sh`: the patches in `runtime/` reproduce its headers from
  upstream's (`runtime/README.md`).
- `fuzz-truncation.py` and `fuzz-mutation.py`: no crashes or hangs on
  truncated or randomly edited inputs.
- `self-host.sh`: upstream cppfront, built from our translation of its own
  `reflect.h2`, `cpp2regex.h2` and `cpp2taylor.h2`, builds without new
  warnings and translates every regression test exactly as upstream's own
  build does; `--full` also runs the regex and autodiff tests against the
  translated headers.
- `strict-compile.sh`: the Cpp1 generated for every regression test and port
  compiles under `-Wall -Wextra -Wpedantic` with no warning that upstream's
  Cpp1 lacks, and prints the expected output under AddressSanitizer, UBSan
  and `_GLIBCXX_ASSERTIONS`. The `strict-compile` test checks a subset with
  `-Werror`; `--matrix` runs every program with g++ and with each installed
  Clang major version (and libc++ when it is installed), failing when there is
  no Clang, and the unit tests' programs.
- `upstream-ports.sh`: upstream cppfront does with each program of
  `tests/ports/upstream/`, one small program per difference, what the
  program's header says. No ctest test runs it.
- `uaf-fuzz.py`, `uaf-mutate.py` and `uaf-api.py`: no last-use move leaves a
  view into a moved object that is used later, in generated cases, mutated
  ports and calls of standard APIs, under the sanitizers.
- `poison-last-use.sh`: every program prints its expected output under
  AddressSanitizer and UBSan with each last-use move poisoned, the source
  reset with its storage released, so a view still into a moved local is
  caught (known false positives in `poison-last-use.skip`). The
  `poison-last-use` test runs the last-use and holder ports.
- `decision-rounds.sh`: Clang's decision round (`docs/LANGUAGE.md`
  "Reference parameters") parses every port once, except those that
  `CMakeLists.txt` lists, whose last uses it must keep unmoved or whose
  function expressions it must make `mutable`; it reports the share
  and the mean time per port.
- `self-host-poison.sh`: builds the self-hosted cppfront under
  AddressSanitizer, UBSan and `_GLIBCXX_DEBUG` as translated, with its
  last-use moves poisoned, and so with
  `-experiment=owning-last-use`; each must translate the regression tests
  and the ports that apply a metafunction, and run the regex and autodiff
  tests, as a build of upstream's own headers does. It takes about an hour,
  so no ctest test runs it.
- `diff-fuzz.py`: random Cpp2 programs translated by cppfrontier and upstream
  compile, run and print the same output (`--seeds A:B` for a longer run).
- `wild-corpus.py`: Cpp2 written outside the project (the repositories at the
  pinned commits in `wild-corpus.json`, and the code blocks of upstream's
  documentation) is accepted, and its Cpp1 compiles, wherever upstream's is,
  unless its `KNOWN` list explains why not. It downloads the code, so only
  the `wild-corpus-manifest` test, which checks the manifest, runs in ctest.

The `scaling` label runs `scaling.py`, which translates large generated
inputs within a time limit that only a linear or near-linear translator
meets, timing the translator alone (`-translate-only`).

Without a build type, CMake builds with `-O2 -g` and keeps assertions;
`-DCMAKE_BUILD_TYPE=Debug` builds unoptimized for a debugger. To build with
Clang, configure with `-DCMAKE_CXX_COMPILER=clang++`. For a sanitizer build,
configure with `-DCPPFRONTIER_SANITIZE=ON`.

Generated code includes the headers in `runtime/`: upstream's runtime with the
patches listed in `runtime/README.md`, under upstream's license
(`runtime/LICENSE`).

## Documentation

- [docs/highlights/](docs/highlights/): the main additions, each with a short
  example.
- [docs/HOW_IT_WORKS.md](docs/HOW_IT_WORKS.md): a brief tour of the design.
- [docs/LANGUAGE.md](docs/LANGUAGE.md): the language rules where the Cpp2
  documentation is silent or open to more than one reading;
  [docs/language/](docs/language/) has a page with the motivation, prior art
  and an example for some of its features and for `-checked-arithmetic`.
- [docs/ARCHITECTURE.md](docs/ARCHITECTURE.md): the pipeline, modules, Cpp2
  coverage, and verification layers.
- [docs/UPSTREAM_DIFFERENCES.md](docs/UPSTREAM_DIFFERENCES.md): every known
  way cppfrontier differs from upstream cppfront.
- [docs/UPSTREAM_AUDIT.md](docs/UPSTREAM_AUDIT.md): comparison with upstream
  behavior, issues, and deliberate differences.
- [docs/TYPE_INFORMATION.md](docs/TYPE_INFORMATION.md): where types come
  from, and the rules shaped by which source a rule reads.
- [docs/DIAGNOSTICS.md](docs/DIAGNOSTICS.md): every diagnostic code, what it
  reports and the section that states its rule.
- [docs/OPEN_QUESTIONS.md](docs/OPEN_QUESTIONS.md): language questions still
  open.
- [docs/EXPERIMENTS.md](docs/EXPERIMENTS.md): opt-in language experiments, and
  how to add and remove one; [docs/experiments/](docs/experiments/) has a page
  per experiment with its motivation, prior art and an example.

## License

cppfrontier is released under the MIT License (`LICENSE`). The runtime headers
in `runtime/` are derived from upstream cppfront and keep its Apache 2.0 with
LLVM Exceptions license (`runtime/LICENSE`).
