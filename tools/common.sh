# Shared settings for the corpus scripts; every value can be overridden.
REPO=$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)
UPSTREAM=$(realpath "${UPSTREAM:-$REPO/../cppfront}")
BIN=$(realpath "${BIN:-$REPO/build/cppfrontier}")
CXX=${CXX:-g++}
R=$UPSTREAM/regression-tests
# The Cpp2 runtime headers that generated code includes (see runtime/README.md).
RUNTIME=$(realpath "${RUNTIME:-$REPO/runtime}")
source "$REPO/tools/pch.sh"
# Upstream expected-output directory for the compiler in use, e.g. clang-19-c++23-libcpp.
RESULTS=${RESULTS:-gcc-14-c++2b}
# The regression tests that tools/upstream-rewrites.pl rewrites first, since
# cppfrontier's rules differ.
REWRITTEN=${REWRITTEN-pure2-last-use pure2-statement-scope-parameters
  pure2-types-order-independence-and-nesting pure2-bugfix-for-assign-expression-list
  pure2-bugfix-for-memberwise-base-assignment pure2-function-typeids
  pure2-types-smf-and-that-1-provide-everything
  pure2-types-smf-and-that-2-provide-mvconstruct-and-cpassign
  pure2-types-smf-and-that-3-provide-mvconstruct-and-mvassign pure2-types-that-parameters
  mixed-forwarding mixed-parameter-passing mixed-parameter-passing-with-forward
  mixed-postfix-expression-custom-formatting}
# upstream_source <test> <directory>: the directory to translate the regression
# test from, <directory> when it is rewritten, which writes it there.
upstream_source() {
  if [[ " "$(echo $REWRITTEN)" " == *" $1 "* ]]; then
    perl "$REPO/tools/upstream-rewrites.pl" "$R/$1.cpp2" > "$2/$1.cpp2"; echo "$2"
  else
    echo "$R"
  fi
}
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
# self_host_rewrite <include>: rewrites upstream's cpp2regex.h2 and
# cpp2taylor.h2 in <include> to mean in cppfrontier what they mean upstream.
# A `next` clause that is a list `(a, b)` is a Cpp1 comma operator upstream and
# an error in cppfrontier (docs/UPSTREAM_AUDIT.md, "Assignments as values"); the
# loop's increments move to the end of its body, which has no `continue`. A
# constructor with one parameter is `explicit` unless `this` is `implicit`
# (docs/LANGUAGE.md), and upstream's code converts a value or list to a
# `taylor`.
self_host_rewrite() {
  perl -0pi -e 's/\n    next \(group_pos \+= group_inc, cur\+\+\)\n/\n\n/ or die;
    s/(\n            if group_pos\* != cur\* \{\n                return false;\n            \}\n        \}\n    )\}/$1group_pos += group_inc; cur++; }/ or die' \
    "$1/cpp2regex.h2" || { echo "cpp2regex.h2 rewrite no longer applies"; return 1; }
  perl -0pi -e 's/operator=:\(out this, d1: R\)/operator=:(implicit out this, d1: R)/ or die;
    s/operator=:\(out this, l: std::initializer_list<R>\)/operator=:(implicit out this, l: std::initializer_list<R>)/ or die' \
    "$1/cpp2taylor.h2" || { echo "cpp2taylor.h2 rewrite no longer applies"; return 1; }
}
