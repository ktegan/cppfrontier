# Shared settings for the corpus scripts; every value can be overridden.
REPO=$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)
UPSTREAM=$(realpath "${UPSTREAM:-$REPO/../cppfront}")
BIN=$(realpath "${BIN:-$REPO/build/cppfrontier}")
CXX=${CXX:-g++}
R=$UPSTREAM/regression-tests
# The Cpp2 runtime headers that generated code includes (see runtime/README.md).
RUNTIME=$(realpath "${RUNTIME:-$REPO/runtime}")
# Upstream expected-output directory for the compiler in use, e.g. clang-19-c++23-libcpp.
RESULTS=${RESULTS:-gcc-14-c++2b}
# The expected output of regression test $1 for upstream's results directory $2:
# a file in tests/corpus/ replaces upstream's where the output deliberately differs,
# and one in tests/corpus/$2/ where it also depends on the compiler.
expected_execution() {
  local f
  for f in "$REPO/tests/corpus/$2/$1.cpp.execution" "$REPO/tests/corpus/$1.cpp.execution" \
           "$R/test-results/$2/$1.cpp.execution"; do
    [ -f "$f" ] && { echo "$f"; return; }
  done
}
