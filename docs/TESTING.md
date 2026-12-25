# Testing

The tests compare against upstream cppfront, which `tools/fetch-upstream.sh`
checks out next to this repository, at `../cppfront`. On Ubuntu 26.04,
`tools/install-packages.sh` installs what they need. Then build everything:

```sh
tools/fetch-upstream.sh
cmake --build build
(cd build && ctest -j6)             # everything; needs g++
(cd build && ctest -j6 -LE corpus)  # all but the corpus checks
(cd build && ctest -j6 -L '^ports$') # the ports, in process
./build/cppfrontier-tests "[cli]"   # one tag: [cli], [lsp], [source-map], ...
```

The unit tests are in `tests/unit/`, and `cppfrontier-tests --list-tags` lists
their tags.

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
- `decision-rounds.sh`: Clang's decision round (`LANGUAGE.md`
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

GitHub runs these tests, except the timing ones (`scaling-cases` and the
labels `scaling` and `perf`), when a release is published or the CI workflow is
started by hand (`.github/workflows/ci.yml`), not for each push or pull
request. When they pass, it publishes the image that the dev container
(`.devcontainer/`) starts from.
