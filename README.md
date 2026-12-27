# cppfrontier

cppfrontier is a Cpp2 compiler based on Herb Sutter's
[cppfront](https://github.com/hsutter/cppfront). It uses Clang to get exact C++
types and can output `.cpp` files or, through LLVM, executables.

```cpp
main: () = {
    names: std::vector<std::string> = ("Ada", "Grace");
    first := names.front()&;
    names.push_back("Edsger");
    std::cout << first* << "\n";
}
```

```
5:18: error: first refers into names, which 'names.push_back("Edsger")' on line 4 may invalidate - take first again after the change, or copy what it refers to before it
```

**[Take the tour](docs/TOUR.md)**: eleven small programs, each with what it prints.

It is experimental: the language can still change, it is tested on Linux only,
and its checks find many memory errors but do not prove a program free of them.

## Highlights

What cppfrontier adds to Cpp2 and cppfront, in more depth.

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
- **[A place to try language ideas](docs/highlights/experiments.md).** Fourteen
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
the language. If you know cppfront,
[Coming from cppfront](docs/COMING_FROM_CPPFRONT.md) lists what to write
differently and how to move a program over.

## Goals

- **A reference implementation that is easy to understand, modify, and
  extend.** Each pipeline stage has one clear input and output, semantic
  transforms are independent of the CLI and editor adapters, and data flow is
  explicit rather than global.
- **A testbed for experiments.** The main use is trying possible new Cpp2
  features or changes to existing ones. Code should be structured so that an
  experiment touches as few stages as possible and is easy to remove.
- **Close to Cpp2.** The default language follows the Cpp2 documentation, and
  cppfront's whole regression corpus is part of the test suite, with small
  edits where a rule here is stricter. cppfrontier departs from cppfront where
  that makes code clearer or safer:
  [Coming from cppfront](docs/COMING_FROM_CPPFRONT.md) has the changes you are
  likely to meet, and [docs/UPSTREAM_DIFFERENCES.md](docs/UPSTREAM_DIFFERENCES.md)
  all of them. Experiments are opt-in, so they never change the default
  language; see [docs/EXPERIMENTS.md](docs/EXPERIMENTS.md).
- **Fairly performant and useful.** The command line accepts upstream's
  flags, so `cppfrontier` can stand in for `cppfront` in a build. It also has a
  language server (`cppfrontier-lsp`) and source maps. Translation alone
  (`-translate-only`) should stay within a small factor of upstream's speed.

## Documentation

- [docs/TOUR.md](docs/TOUR.md): eleven small programs that show what is new.
- [docs/COMING_FROM_CPPFRONT.md](docs/COMING_FROM_CPPFRONT.md): what to change in
  code written for cppfront.
- [docs/highlights/](docs/highlights/): the main additions, each with a short
  example.
- [docs/HOW_IT_WORKS.md](docs/HOW_IT_WORKS.md): a brief tour of the design.
- [docs/LANGUAGE.md](docs/LANGUAGE.md): the language rules where the Cpp2
  documentation is silent or open to more than one reading;
  [docs/language/](docs/language/) has a page with the motivation, prior art
  and an example for some of its features and for `-checked-arithmetic`.
- [docs/USING.md](docs/USING.md): building, the command line's modes and flags.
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
