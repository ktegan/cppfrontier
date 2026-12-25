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

## Quick start

To try it in your browser,
[open the repository in GitHub Codespaces](https://codespaces.new/ktegan/cppfrontier):
the compiler is installed as `cppfrontier`, and the editor shows its errors as
you type. In VS Code with Docker, "Reopen in Container" gives the same.

To build it on Debian or Ubuntu, with Clang and LLVM 21 from
[apt.llvm.org](https://apt.llvm.org) where the distribution lacks them:

```sh
sudo apt install cmake ninja-build g++ clang-21 libclang-21-dev llvm-21-dev
git clone https://github.com/ktegan/cppfrontier && cd cppfrontier
cmake -B build -G Ninja
cmake --build build --target cppfrontier-bin cppfrontier-lsp
```

The build takes about five minutes on 16 cores, and 3 GB of disk.

Then, with `hello.cpp2`:

```cpp
main: () = {
    names: std::vector<std::string> = ("Ada", "Grace");
    for names do (name) { std::cout << "Hello, (name)$!\n"; }
}
```

```sh
$ build/cppfrontier -exe hello hello.cpp2 && ./hello
hello.cpp2... ok (all Cpp2, passes safety checks)

Hello, Ada!
Hello, Grace!
```

New to Cpp2? Start with the
[cppfront documentation](https://hsutter.github.io/cppfront/), which describes
the language that cppfrontier compiles by default.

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

## Building and using it

CMake looks for Clang and LLVM 21 in `/usr/lib/llvm-21`, or in the prefix given
as `-DCPPFRONTIER_LLVM_ROOT=...`, and stops if the LLVM it finds is not 21.
Clang compiles against the system's libstdc++, its default on Linux. CMake
fetches lexy and Catch2. [docs/TESTING.md](docs/TESTING.md) describes the
tests and the sanitizer and debug builds.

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
- [docs/TESTING.md](docs/TESTING.md): how to run the tests, and what each checks.
- [docs/DIAGNOSTICS.md](docs/DIAGNOSTICS.md): every diagnostic code, what it
  reports and the section that states its rule.
- [docs/OPEN_QUESTIONS.md](docs/OPEN_QUESTIONS.md): language questions still
  open.
- [docs/EXPERIMENTS.md](docs/EXPERIMENTS.md): opt-in language experiments, and
  how to add and remove one; [docs/experiments/](docs/experiments/) has a page
  per experiment with its motivation, prior art and an example.

## Contributing

Bug reports, language ideas and experiments are welcome.
[CONTRIBUTING.md](CONTRIBUTING.md) says where to start.

## License

cppfrontier is released under the MIT License (`LICENSE`). The runtime headers
in `runtime/` are derived from upstream cppfront and keep its Apache 2.0 with
LLVM Exceptions license (`runtime/LICENSE`).
