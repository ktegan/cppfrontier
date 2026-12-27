#!/bin/bash
# Translate, compile, and run each upstream mixed-*.cpp2 regression test, and
# compare its output with upstream's gcc-14 .execution results. A result in
# tests/corpus/ replaces upstream's where the output deliberately differs (see
# expected_execution in common.sh).
# usage: [BIN=...] [UPSTREAM=...] [OUT=...] [JOBS=...] tools/corpus-mixed.sh
# Exits with status 1 on any failure other than the files named in $ALLOW
# (space-separated), including a program killed by a signal or the timeout, or
# when a *-error test is not rejected with status 1.
source "$(dirname "$0")/common.sh"
OUT=${OUT:-$REPO/build/corpus/mixed}; mkdir -p "$OUT"; OUT=$(realpath "$OUT"); cd "$OUT" || exit 1
export BIN CXX UPSTREAM RUNTIME REPO REWRITTEN R RESULTS
rm -f ./*.result ./*.execution

# Each file is checked in its own directory, and its result written to $n.result.
check() {
  n=$(basename "$1" .cpp2); dir=$PWD/$n; mkdir -p "$dir"
  # Upstream tests include their own headers relative to the test directory.
  # A *-error test is checked by the in-process Clang too, which runs the typed checks.
  src=$(upstream_source "$n" "$dir")
  mode=-translate-only; [[ $n == *-error ]] && mode=-include-std
  (cd "$src" && timeout 120 "$BIN" $mode "$n.cpp2" -o "$dir/$n.cpp") > "$dir/$n.tr" 2>&1; status=$?
  if [[ $n == *-error ]]; then
    # A crash or a timeout is not a rejection.
    if [ $status -eq 0 ]; then echo "error $n: translated (expected error)"
    elif [ $status -eq 1 ]; then echo "error $n: rejected"
    else echo "error $n: crashed or timed out (status $status)"
    fi > "$n.result"
    rm -rf "$dir"; return
  fi
  if [ $status -ne 0 ]; then
    echo "tfail $n: $(grep -m1 ": error:" "$dir/$n.tr")" > "$n.result"; rm -rf "$dir"; return
  fi
  cd "$dir" || return
  if ! timeout 120 $CXX $(pch_flags c++23-pthread "$RUNTIME" "$n.cpp") \
       -std=c++23 -I"$RUNTIME" -pthread -x c++ "$n.cpp" -o test.exe \
       2> "$n.cc"; then
    echo "cfail $n: $(grep -m1 'error' "$n.cc")" > "../$n.result"; cd ..; rm -rf "$dir"; return
  fi
  timeout 60 ./test.exe > "../$n.execution" 2>&1; status=$?
  cd ..; rm -rf "$dir"
  expected=$(expected_execution "$n" "$RESULTS")
  # A program killed by a signal or by the timeout is wrong whatever it printed.
  if [ $status -ge 124 ] ||
     { [ -f "$expected" ] && ! diff -q <(sed -E 's/auto:[0-9]+/auto:N/g' "$expected") \
       <(sed -E 's/auto:[0-9]+/auto:N/g' "$n.execution") > /dev/null; }; then
    echo "exit status $status" >> "$n.execution"
    echo "wrong $n" > "$n.result"
  else
    echo "ok $n" > "$n.result"
  fi
}
export -f check upstream_source expected_execution pch_flags
ls "$R"/mixed-*.cpp2 | xargs -P "${JOBS:-$(nproc)}" -I{} bash -c 'check {}'
for kind in tfail cfail wrong ok; do
  grep -h "^$kind " ./*.result | sed "s/^$kind //" | sort > "$kind.txt"
done
grep -h "^error " ./*.result | sed "s/^error //" | sort > errtests.txt
echo "ok=$(wc -l < ok.txt) tfail=$(wc -l < tfail.txt) cfail=$(wc -l < cfail.txt)" \
  "wrong=$(wc -l < wrong.txt) (error tests: $(grep -c rejected errtests.txt)/$(wc -l < errtests.txt) rejected)"
failures=$(cat tfail.txt cfail.txt wrong.txt <(grep -v ': rejected$' errtests.txt) | cut -d: -f1 |
  grep -vxF -f <(tr ' ' '\n' <<< "${ALLOW:-}" | grep .))
[ -z "$failures" ] || { echo "failing:" $failures; exit 1; }
