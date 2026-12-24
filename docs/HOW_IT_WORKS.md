# How it works

A short tour of the design. [ARCHITECTURE.md](ARCHITECTURE.md) is the full
description.

cppfrontier has two halves. The **translator** turns Cpp2 into C++ using only
what the Cpp2 source says. **Clang**, linked in as a library, then compiles that
C++, and what it learned is carried back to the Cpp2 source for the checks
that need exact types.

```text
 hello.cpp2
     |
     |  TRANSLATOR
     v
  read ------> split the file into Cpp1 and Cpp2 sections, and into tokens
  parse -----> a syntax tree
  build IR --> the program's declarations, each name with a stable identity
  reflect ---> metafunctions (@struct, @adt, @trait, ...) add declarations
  analyze ---> initialization, last uses, checks that need no exact types
  lower -----> C++ text, plus a map from each piece of it to its Cpp2 source
     |
     |  CLANG (skipped by -translate-only)
     v
  parse -----> Clang parses the C++, against a precompiled Cpp2 runtime
  bind ------> its types, calls and declarations are matched to Cpp2 code
  check -----> dangling views, exhaustive inspect, use after move, ...
  finish ----> hello.cpp, an object file, or an executable
```

## The translator

Each stage takes the previous stage's result and returns a new one; there is
no global state, so files are translated in parallel.

| Stage | Where | Notes |
|---|---|---|
| Read | `src/source.cpp`, `src/lexy_lexer.cpp` | A file may mix Cpp1 and Cpp2; Cpp1 passes through unchanged. |
| Parse | `src/parser.cpp`, `src/statement_parser.cpp`, `src/expression_parser.cpp` | A hand-written recursive-descent parser. |
| Build IR | `src/ir_builder.cpp`, `include/cppfrontier/ir.hpp` | The representation every later stage reads. |
| Reflect | `src/reflection.cpp`, `src/metafunctions/`, `src/trait_metafunction.cpp` | A metafunction reads a type and adds members or declarations. |
| Analyze | `src/safety.cpp`, `src/flow/` | Decides where a name's last use is, so it can be moved. |
| Lower | `src/lowering.cpp`, `src/emitter.cpp` | Writes the C++ and the source map. |

The translator does not know C++ types. It does not know what
`names.size()` returns, because it has not read `<vector>`. Where the
translation depends on such a type, it writes C++ that decides at compile
time, such as an `if constexpr` or a `static_assert`.

## What we ask Clang

Finding out what `names.size()` returns takes a C++ compiler: headers,
templates and overload resolution. So cppfrontier asks one. Clang parses the
generated C++ in the same process, and three things come back.

**Its errors.** Each is placed on the Cpp2 token it is about, reworded, and
its types spelled in Cpp2. Several errors with one cause become one.

**Facts.** Clang's syntax tree is walked, and each node is matched, through
the map that lowering made, to the Cpp2 expression it came from. For

```cpp
total := names.size();
```

the facts say that `total` is a `std::size_t`, that the call is to
`std::vector<std::string>::size`, and that this function is `const`. In a
template there is one set of facts for each instantiation. The checks read
these through `src/facts.hpp`, which does not mention Clang, so a check is
ordinary code over Cpp2 declarations. The language server answers hover and
completion from the same facts.

**Which moves to undo.** Lowering moves a name at its last use without knowing
what every callee accepts. When a move makes a call invalid, as when the
callee takes a non-const reference, that move is taken back and the file is
lowered and parsed again. Most files need one parse.

The generated C++ never depends on Clang to compile; GCC works too.

## Where to make a change

| To add | Start in |
|---|---|
| A metafunction | `src/metafunctions/` and the table in `src/reflection.cpp` |
| A check that needs no types | a file in `src/` or `src/check/`, and the table in `src/check/runner.cpp` |
| A check that needs exact types | the same, as a *typed* check that reads `facts` ([steps](ARCHITECTURE.md#adding-a-typed-check)) |
| New syntax | the parser, the IR and lowering, behind an experiment ([steps](EXPERIMENTS.md#adding-one)) |
| A better error message | `src/clang/phrasing.cpp`, `src/clang/diag.cpp` |

Only `src/clang/` includes Clang's headers. The command line (`src/main.cpp`)
and the language server (`src/language_server.cpp`) are thin layers over the
same library.

## How it is tested

- `tests/unit/`: each stage on its own.
- `tests/ports/`: small programs with their expected output or errors, each run
  through the built-in Clang and again through GCC.
- cppfront's own regression tests: they must translate, compile and print what
  they do with cppfront, apart from listed differences.
- Fuzzers, sanitizer runs, and a build of cppfront from our translation of its
  own Cpp2 sources.
