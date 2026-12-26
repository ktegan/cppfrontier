# One command, and errors about your code

cppfront turns Cpp2 into C++ and leaves the rest to your C++ compiler, whose
errors are then about generated code. cppfrontier has Clang built in. It
checks and compiles your program in one step and reports everything in terms
of the Cpp2 you wrote.

## Build and run

```sh
cppfrontier -exe hello -O2 hello.cpp2 && ./hello   # compile and link
cppfrontier -exe app -g *.cpp2                     # several files, with debug information
cppfrontier hello.cpp2                             # check, and write hello.cpp
```

With `-g`, a debugger steps through the Cpp2 source: breakpoints, backtraces
and variables all refer to your `.cpp2` file.

You can still use another C++ compiler. The generated C++ is standard and
works with GCC, and `-translate-only` skips Clang altogether, as cppfront does.

## Readable errors

```cpp
#include <string>
#include <vector>

greet: (name: std::string, times: int) = { _ = name; _ = times; }

main: () = {
    names: std::vector<std::string> = ("Ada",);
    greet(3, names);
    count: int = names;
    std::cout << count;
}
```

```
8:11: error: argument 1 of 'greet' has type 'int', which does not convert to 'const std::string'
4:1: note: candidate 'greet'
9:5: error: no conversion from 'std::vector<std::string>' to 'int'
```

Types are spelled as Cpp2 and places are your lines and columns. For the same
file GCC, given cppfront's output, prints more than 30 lines that mention
`cpp2::impl::in<std::__cxx11::basic_string<char> >`.

## In your editor

`cppfrontier-lsp` is a language server, built beside the compiler. It
speaks the standard Language Server Protocol over standard input and output,
so any editor with an LSP client can use it. It provides:

- errors and warnings as you type;
- types on hover, and signature help in calls;
- completion of members, scopes and metafunctions;
- go to definition, find references, rename and document symbols.

Because the answers come from Clang, hover on `total := names.size()` says
`total: std::size_t`, and completion after `names.` lists the real members of
`std::vector`.

For example, in Neovim 0.11 or later:

```lua
vim.filetype.add({ extension = { cpp2 = 'cpp2', h2 = 'cpp2' } })
vim.lsp.config('cppfrontier', { cmd = { '/path/to/build/cppfrontier-lsp' }, filetypes = { 'cpp2' } })
vim.lsp.enable('cppfrontier')
```

Flags such as experiments go in `init_options`:
`{ flags = { '-experiment=trait' } }`.

In VS Code, any generic LSP client extension can start it;
`.devcontainer/devcontainer.json` names one and its settings.

## Read more

- [How it works](../HOW_IT_WORKS.md): how Clang's results get back to your
  source.
- [Diagnostics](../DIAGNOSTICS.md): every error and warning, by code.
